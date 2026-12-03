# dst_rt_lib.py — DST (Direct Stream Transfer, ISO/IEC 14496-3 subpart 10).
# Единый модуль: дословный Python-порт декодера dst_dec.c (валидирован на
# реальном DFF, md5 185143ca4f799006221317f759c3423a) + писатели-зеркала +
# DST-энкодер (инкрементальная интервальная формулировка) + контейнеры DFF/DSTF.
# Python 3.9+.

MASK32 = 0xFFFFFFFF

def av_log2(v):
    return v.bit_length() - 1

def cdiv(a, b):
    """C-шное целочисленное деление к нулю."""
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q

def i16(x):
    x &= 0xFFFF
    return x - 0x10000 if x >= 0x8000 else x

FF_REVERSE128 = [int(format(i, '08b')[::-1], 2) for i in range(128)]
assert FF_REVERSE128[1] == 0x80 and FF_REVERSE128[2] == 0x40 and FF_REVERSE128[127] == 0xFE

def prob_dst_x_bit(c):
    return (FF_REVERSE128[c & 127] >> 1) + 1

# ------------------------------- читатель -----------------------------------
class BR:
    """Дословно gb_get_bits: на обрыве -1 (частично прочитанные биты
    позицию продвинули), значение при этом теряется целиком."""
    __slots__ = ('d', 'bit_len', 'p')

    def __init__(self, data):
        self.d = data
        self.bit_len = len(data) * 8
        self.p = 0

    def get(self, n):
        v = 0
        for _ in range(n):
            if self.p >= self.bit_len:
                return -1
            v = (v << 1) | ((self.d[self.p >> 3] >> (7 - (self.p & 7))) & 1)
            self.p += 1
        return v

    def bits_left(self):
        return self.bit_len - self.p

def gb_get_sbits(b, n):
    v = b.get(n)
    if v < 0:
        return v
    if v & (1 << (n - 1)):
        v -= (1 << n)
    return v

def ur_golomb_jpegls(b, k):
    limit = b.bits_left()
    if limit <= 0:
        return -1
    i = 0
    while i < limit and b.get(1) == 0:
        i += 1
    if i >= limit - 1:
        return -1
    buf = 0
    if k > 0:
        buf = b.get(k)
        if buf < 0:
            return -1
    return (i << k) + buf

def sr_golomb_dst(b, k):
    v = ur_golomb_jpegls(b, k)
    if v and b.get(1):
        v = -v
    return v

# ------------------------------- таблицы ------------------------------------
FSETS_CODE_PRED = [[-8], [-16, 8], [-9, -5, 6]]
PROBS_CODE_PRED = [[-8], [-16, 8], [-24, 24, -8]]

def read_map(b, channels):
    elements = 1
    map_ = [0] * channels
    if b.get(1) == 0:
        for ch in range(1, channels):
            bits = av_log2(elements) + 1
            v = b.get(bits)
            if v < 0:
                return None
            map_[ch] = v
            if v == elements:
                elements += 1
                if elements >= 12:
                    return None
            elif v > elements:
                return None
        return elements, map_
    return 1, [0] * channels

def read_uncoded_coeff(b, n, coeff_bits, is_signed, offset):
    out = []
    for _ in range(n):
        if is_signed:
            out.append(gb_get_sbits(b, coeff_bits) + offset)
        else:
            out.append(b.get(coeff_bits) + offset)
    return out

def read_table(b, elements, code_pred, length_bits, coeff_bits, is_signed, offset):
    lengths, coeffs = [], []
    for _ in range(elements):
        l = b.get(length_bits)
        if l < 0:
            return None
        length = l + 1
        if b.get(1) == 0:
            cs = read_uncoded_coeff(b, length, coeff_bits, is_signed, offset)
        else:
            method = b.get(2)
            if method == 3:
                return None
            cs = read_uncoded_coeff(b, method + 1, coeff_bits, is_signed, offset)
            lsb = b.get(3)
            cs += [0] * (length - len(cs))
            for j in range(method + 1, length):
                x = 0
                for kk in range(method + 1):
                    x += code_pred[method][kk] * cs[j - kk - 1]
                c = sr_golomb_dst(b, lsb)
                if x >= 0:
                    c -= cdiv(x + 4, 8)
                else:
                    c += cdiv(-x + 3, 8)
                if not is_signed:
                    if c < offset or c >= offset + (1 << coeff_bits):
                        return None
                cs[j] = c
        lengths.append(length)
        coeffs.append(cs)
    return lengths, coeffs

# --------------------------- арифметический дек ------------------------------
def ac_get(a, c, p, b):
    k = (a >> 8) | ((a >> 7) & 1)
    q = k * p
    a_q = a - q
    e = 1 if c < a_q else 0
    if e:
        a = a_q
    else:
        a = q
        c = (c - a_q) & MASK32
    if a < 2048:
        n = 11 - av_log2(a)
        a <<= n
        nb = b.get(n)
        if nb < 0:
            nb = 0
        c = ((c << n) | nb) & MASK32
    return a, c, e

def build_filter(lengths, coeffs):
    filt = []
    for i in range(len(lengths)):
        length = lengths[i]
        rows = []
        for j in range(16):
            total = length - j * 8
            total = 8 if total > 8 else (0 if total < 0 else total)
            row = []
            for k in range(256):
                v = 0
                for l in range(total):
                    v += (((k >> l) & 1) * 2 - 1) * coeffs[i][j * 8 + l]
                if not (-32768 <= v <= 32767):
                    return None
                row.append(v)
            rows.append(row)
        filt.append(rows)
    return filt

def _predict(filt_fe, st):
    s = 0
    for j in range(16):
        s += filt_fe[j][(st >> (8 * j)) & 0xFF]
    return i16(s)

# --------------------------- декодер фрейма ----------------------------------
def decode_frame(data, channels, samples_per_frame):
    """Дословный порт dst_decode_frame. Возвращает (bytes, None) или (None, err)."""
    if len(data) <= 1:
        return None, 'short frame'
    frame_bytes = samples_per_frame // 8 * channels
    out = bytearray(frame_bytes)
    b = BR(data)

    if b.get(1) == 0:
        b.get(1)
        if b.get(6) != 0:
            return None, 'pad'
        total = frame_bytes
        n = min(len(data) - 1, total)
        out[:n] = data[1:1 + n]
        for i in range(n, total):
            out[i] = 0x69
        return bytes(out), None

    if b.get(1) != 1:
        return None, 'not same segmentation'
    if b.get(1) != 1:
        return None, 'not same seg all ch'
    if b.get(1) != 1:
        return None, 'not end of ch seg'
    same_map = b.get(1)

    r = read_map(b, channels)
    if r is None:
        return None, 'fsets map'
    felems, map_fe = r
    if same_map:
        pelems = felems
        map_pe = list(map_fe)
    else:
        r = read_map(b, channels)
        if r is None:
            return None, 'probs map'
        pelems, map_pe = r

    half_prob = [b.get(1) for _ in range(channels)]

    rt = read_table(b, felems, FSETS_CODE_PRED, 7, 9, True, 0)
    if rt is None:
        return None, 'fsets table'
    flen, fcoeff = rt
    rt = read_table(b, pelems, PROBS_CODE_PRED, 6, 7, False, 1)
    if rt is None:
        return None, 'probs table'
    plen, pcoeff = rt

    if b.get(1) != 0:
        return None, 'reserve bit'
    c0 = b.get(12)
    a, c = 4095, c0 & MASK32

    filt = build_filter(flen, fcoeff)
    if filt is None:
        return None, 'filter int16'

    status = [int.from_bytes(b'\xAA' * 16, 'little')] * channels

    a, c, _ = ac_get(a, c, prob_dst_x_bit(fcoeff[0][0]), b)

    for i in range(samples_per_frame):
        obase = (i >> 3) * channels
        for ch in range(channels):
            fe = map_fe[ch]
            st = status[ch]
            predict = _predict(filt[fe], st)
            if (not half_prob[ch]) or i >= flen[fe]:
                pe = map_pe[ch]
                index = (abs(predict)) >> 3
                pl = plen[pe]
                prob = pcoeff[pe][index if index < pl else pl - 1]
            else:
                prob = 128
            a, c, e = ac_get(a, c, prob, b)
            v = ((predict >> 15) ^ e) & 1
            out[obase + ch] |= v << (7 - (i & 7))
            status[ch] = ((st << 1) | v) & ((1 << 128) - 1)
    return bytes(out), None

def extract_dstf_frames(data):
    """Сканирование DSTF-чанков с ресинком (как decode_stream бенча)."""
    frames = []
    off = 0
    n = len(data)
    while off + 12 <= n:
        if data[off:off + 4] != b'DSTF':
            scan = off + 1
            while scan + 4 <= n and data[scan:scan + 4] != b'DSTF':
                scan += 1
            if scan + 4 > n:
                break
            off = scan
            continue
        sz = int.from_bytes(data[off + 4:off + 12], 'big')
        if off + 12 + sz > n:
            break
        frames.append(bytes(data[off + 12:off + 12 + sz]))
        off += 12 + sz + (sz & 1)
    return frames

# ------------------------------- писатель ------------------------------------
class BW:
    def __init__(self):
        self.bits = []

    def put(self, v, n):
        for i in range(n - 1, -1, -1):
            self.bits.append((v >> i) & 1)

    def tobytes(self):
        bits = self.bits + [0] * (-len(self.bits) % 8)
        out = bytearray(len(bits) // 8)
        for i, bit in enumerate(bits):
            if bit:
                out[i >> 3] |= 1 << (7 - (i & 7))
        return bytes(out)

def put_sr_golomb(bw, v, k):
    u = abs(v)
    q = u >> k
    for _ in range(q):
        bw.put(0, 1)
    bw.put(1, 1)
    if k:
        bw.put(u & ((1 << k) - 1), k)
    if u:
        bw.put(1 if v < 0 else 0, 1)

def write_map(bw, map_, channels):
    if all(v == 0 for v in map_):
        bw.put(1, 1)
        return
    bw.put(0, 1)
    elems = 1
    for ch in range(1, channels):
        bits = av_log2(elems) + 1
        bw.put(map_[ch], bits)
        if map_[ch] == elems:
            elems += 1

def map_elements(map_, channels):
    elems = 1
    for ch in range(1, channels):
        if map_[ch] == elems:
            elems += 1
    return elems

def write_table(bw, lengths, coeffs, is_signed, coeff_bits, length_bits, code_pred, coded, offset):
    """coded: список по элементам — None (uncoded) или method (0..2).
    Сырые биты = значение - offset (как читает read_uncoded_coeff)."""
    mask = (1 << coeff_bits) - 1
    for i in range(len(lengths)):
        bw.put(lengths[i] - 1, length_bits)
        m = coded[i] if coded else None
        if m is None:
            bw.put(0, 1)
            for c in coeffs[i]:
                bw.put((c - offset) & mask, coeff_bits)
        else:
            bw.put(1, 1)
            bw.put(m, 2)
            for c in coeffs[i][:m + 1]:
                bw.put((c - offset) & mask, coeff_bits)
            bw.put(0, 3)  # lsb_size = 0
            pred = code_pred[m]
            for j in range(m + 1, lengths[i]):
                x = 0
                for kk in range(m + 1):
                    x += pred[kk] * coeffs[i][j - kk - 1]
                c = coeffs[i][j]
                if x >= 0:
                    g = c + cdiv(x + 4, 8)
                else:
                    g = c - cdiv(-x + 3, 8)
                put_sr_golomb(bw, g, 0)

# ------------------------------- энкодер -------------------------------------
class FrameSpec:
    __slots__ = ('channels', 'samples_per_frame', 'dsd_rate', 'same_map',
                 'map_fe', 'map_pe', 'flen', 'fcoeff', 'fcoded',
                 'plen', 'pcoeff', 'pcoded', 'half_prob')

    def __init__(self, channels, samples_per_frame, dsd_rate, same_map,
                 map_fe, map_pe, flen, fcoeff, fcoded,
                 plen, pcoeff, pcoded, half_prob):
        self.channels = channels
        self.samples_per_frame = samples_per_frame
        self.dsd_rate = dsd_rate
        self.same_map = same_map
        self.map_fe = list(map_fe)
        self.map_pe = list(map_pe)
        self.flen = list(flen)
        self.fcoeff = [list(c) for c in fcoeff]
        self.fcoded = list(fcoded)
        self.plen = list(plen)
        self.pcoeff = [list(c) for c in pcoeff]
        self.pcoded = list(pcoded)
        self.half_prob = list(half_prob)

def build_events(spec, dsd):
    ch_n = spec.channels
    filt = build_filter(spec.flen, spec.fcoeff)
    status = [int.from_bytes(b'\xAA' * 16, 'little')] * ch_n
    events = [(prob_dst_x_bit(spec.fcoeff[0][0]), 1)]
    for i in range(spec.samples_per_frame):
        obase = (i >> 3) * ch_n
        for ch in range(ch_n):
            st = status[ch]
            predict = _predict(filt[spec.map_fe[ch]], st)
            if (not spec.half_prob[ch]) or i >= spec.flen[spec.map_fe[ch]]:
                pe = spec.map_pe[ch]
                index = abs(predict) >> 3
                pl = spec.plen[pe]
                prob = spec.pcoeff[pe][index if index < pl else pl - 1]
            else:
                prob = 128
            v = (dsd[obase + ch] >> (7 - (i & 7))) & 1
            residual = ((predict >> 15) & 1) ^ v
            events.append((prob, residual))
            status[ch] = ((st << 1) | v) & ((1 << 128) - 1)
    return events

def encode_frame(spec, dsd):
    """Синтез сжатого DST-фрейма. Инкрементальная интервальная формулировка:
    декодерская эволюция (a, c) сама задаёт интервал X ∈ [D, D+W); X = S+D —
    минимальный допустимый поток. Без DFS и откатов."""
    events = build_events(spec, dsd)
    a = 4095
    D, W, S = 0, 4096, 0
    renorms = []
    for p, req in events:
        k = (a >> 8) | ((a >> 7) & 1)
        q = k * p
        a_q = a - q
        if req == 1:
            hi = min(D + W, a_q)
            if D >= hi:
                return None
            W = hi - D
            a = a_q
        else:
            m = max(D, a_q)
            if m >= D + W:
                return None
            D = m - a_q
            W = D + W - m
            S += a_q
            a = q
        if a < 2048:
            n = 11 - av_log2(a)
            a <<= n
            D <<= n
            W <<= n
            S <<= n
            renorms.append(n)
    X = S + D
    N = sum(renorms)
    c0 = X >> N
    blocks = []
    tail = N
    for n in renorms:
        tail -= n
        blocks.append((X >> tail) & ((1 << n) - 1))
    # сборка фрейма
    bw = BW()
    bw.put(1, 1)                      # сжатый
    bw.put(1, 1); bw.put(1, 1); bw.put(1, 1)   # same segmentation ×3
    bw.put(1 if spec.same_map else 0, 1)
    write_map(bw, spec.map_fe, spec.channels)
    if not spec.same_map:
        write_map(bw, spec.map_pe, spec.channels)
    for ch in range(spec.channels):
        bw.put(spec.half_prob[ch], 1)
    write_table(bw, spec.flen, spec.fcoeff, True, 9, 7, FSETS_CODE_PRED, spec.fcoded, 0)
    write_table(bw, spec.plen, spec.pcoeff, False, 7, 6, PROBS_CODE_PRED, spec.pcoded, 1)
    bw.put(0, 1)                      # резервный бит
    bw.put(c0, 12)
    for n, blk in zip(renorms, blocks):
        bw.put(blk, n)
    return bw.tobytes()

# ------------------------------ контейнеры -----------------------------------
def make_dstf(payload):
    out = bytearray(b'DSTF')
    out += len(payload).to_bytes(8, 'big')
    out += payload
    if len(payload) & 1:
        out.append(0)
    return bytes(out)

def make_dff(frames, channels, dsd_rate):
    """frames — список payload'ов DSTF (байт типа + тело)."""
    PROP_SIZE = 81
    body = bytearray()
    body += b'DSD '
    body += (0).to_bytes(8, 'big')          # размер заполним в конце
    dsd_pos = 4
    # PROP
    prop = bytearray(b'DST ')
    prop += (PROP_SIZE - 12).to_bytes(8, 'big')
    fields = bytearray()
    fields += (1).to_bytes(2, 'big')                       # FSID
    fields += len(frames).to_bytes(8, 'big')               # numFrames
    fields += channels.to_bytes(2, 'big')                  # numChannels
    fields += dsd_rate.to_bytes(4, 'big')                  # sampleRate
    fields += (1).to_bytes(2, 'big')                       # bitPerSample
    fields += (0).to_bytes(2, 'big')                       # channelType
    fields += (0).to_bytes(2, 'big')                       # channelID
    prop += fields
    prop += bytes(PROP_SIZE - 12 - len(fields))
    body += b'PROP' + len(prop).to_bytes(8, 'big') + prop
    if len(prop) & 1:
        body.append(0)
    # FRTE
    frte = len(frames).to_bytes(8, 'big') + (75).to_bytes(8, 'big')
    body += b'FRTE' + len(frte).to_bytes(8, 'big') + frte
    # DSTF
    for payload in frames:
        body += make_dstf(payload)
    # DSD-размер
    body[dsd_pos + 4:dsd_pos + 12] = (len(body) - 12).to_bytes(8, 'big')
    out = bytearray(b'FRM8') + (0).to_bytes(8, 'big') + body
    out[4:12] = (len(out) - 12).to_bytes(8, 'big')
    return bytes(out)

def dsd_interleave_random(channels, samples_per_frame, seed):
    import random
    rng = random.Random(seed)
    n_bytes = samples_per_frame // 8 * channels
    return bytes(rng.getrandbits(8) for _ in range(n_bytes))

def roundtrip(spec, dsd):
    frame = encode_frame(spec, dsd)
    if frame is None:
        return None, 'encode: empty interval'
    dec, err = decode_frame(frame, spec.channels, spec.samples_per_frame)
    if err:
        return None, 'decode: ' + err
    return (frame, None) if dec == dsd else (None, 'mismatch')

if __name__ == '__main__':
    # selftest: 2ch сжатый, случайный DSD
    import random, sys
    samples, ch_n = 37632, 2
    spec = FrameSpec(ch_n, samples, 2822400, True,
                     [0, 0], [0, 0],
                     [16], [[-3, 5, -7, 11, -13, 17, -19, 23, -29, 31, -37, 41, -43, 47, -53, 59]], [None],
                     [16], [[1, 2, 3, 5, 8, 13, 21, 34, 55, 89, 100, 110, 120, 126, 64, 32]], [None],
                     [0, 0])
    dsd = dsd_interleave_random(ch_n, samples, 42)
    frame, err = roundtrip(spec, dsd)
    if err:
        print('FAIL:', err)
        sys.exit(1)
    print('PASS: 2ch roundtrip, frame =', len(frame), 'bytes')
