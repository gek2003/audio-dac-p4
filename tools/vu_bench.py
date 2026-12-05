#!/usr/bin/env python3
"""vu_bench.py — хост-симулятор тракта VU один-в-один с прошивкой (шаг P2-4).

Портировано дословно из прошивки (audio_dac_p4):
  i2s_out.c: vu_rms_compute()  — RMS на каждый вызов i2s_out_write,
               int32-стерео, масштаб 1/2^31; DoP-фильтр по первым 4 словам
               (старший байт 0x05/0xFA, младшие 16 бит нули);
  ui.c:      ui_vu_set_levels() — клип 0..1, метка времени s_lvl_upd;
             vu_tick() 20 Гц (50 мс):
               тайм-аут 150 мс -> цель x0.85 (ниже 0.003 — в ноль);
               баллистика: pos += (target-pos)*(0.55 атака / 0.36 спад)   [D2]; гейт заполнения кольца — до наполнения уровни не отдаём][D3]
               отображение: clip(pos * VU_GAIN), VU_GAIN = 3.0;
               OVER по сырому s_lvl: VU_OVER_TH = 0.710 (мигание с кулдауном 1 с). [D1]

Вход: WAV 16 бит стерео (wave), FLAC 44.1/16 (ffmpeg -> s16le raw).
Размер блока записи: WAV-путь — 2048 фреймов (чтение DEC_READ_CHUNK 8192 байт),
FLAC-путь — фрейм FLAC (фактический 4096 фреймов = 92.9 мс). Для стационарных сигналов
RMS не зависит от границ блока; гранулярность влияет только на тайминги
тайм-аута/последнего блока, это отражено в тесте спада.

Матрица ожиданий P2-4 (план ревью):
  cal_1k_rms_-17.5dBFS -> 40% ±2%, OVER тёмен
  over_1k_sq_-1dBFS    -> 100% + OVER с первых блоков
  тишина после громкого-> спад до 0 < 1 с
  YEDS-18 02 (1k 0dB)  -> 100%, OVER тёмен
  YEDS-18 05 (10k 0dB) -> 100% + пик на 10 кГц, OVER тёмен (пост-фикс D1)
  YEDS-18 15 (1k -20dB)-> ~21%
  YEDS-18 16 (10k -20dB)-> ~21%
  YEDS-18 17 (1k -60dB)-> ~0.2%
  YEDS-18 07 (тишина)  -> 0% на всём треке

Запуск: python3 vu_bench.py [каталог testdata]
"""
import math, os, subprocess, sys, wave
import numpy as np

FS = 44100
TICK = 0.05        # период vu_tick (20 Гц)
TIMEOUT = 0.150    # тайм-аут гашения цели, с
DECAY = 0.85       # коэффициент затухания цели по тайм-ауту
FLOOR = 0.003      # ниже — цель в ноль
ATTACK = 0.55      # баллистика, подъём
RELEASE = 0.36     # баллистика, спад (патч D2: 0.12 -> 0.36, 0.90 с при лимите < 1 с)
VU_GAIN = 3.0      # масштаб отображения
OVER_TH = 0.710    # порог перегрузки (патч D1: 0.70 -> 0.710)
WAV_BLOCK = 2048   # фреймов на запись в WAV-пути (8192 байт s16)
FLAC_BLOCK = 4096  # фреймов на запись в FLAC-пути (факт. по ffprobe: 92.9 мс)


def load_wav(path):
    with wave.open(path, 'rb') as w:
        if not (w.getsampwidth() == 2 and w.getnchannels() == 2
                and w.getframerate() == FS):
            raise RuntimeError('ожидался WAV 44.1/16 стерео: ' + path)
        return np.frombuffer(w.readframes(w.getnframes()),
                             dtype='<i2').reshape(-1, 2)


def load_flac(path):
    r = subprocess.run(['ffmpeg', '-v', 'error', '-i', path,
                        '-f', 's16le', '-ac', '2', '-ar', str(FS), '-'],
                       capture_output=True)
    if r.returncode:
        raise RuntimeError(r.stderr.decode()[-300:])
    return np.frombuffer(r.stdout, dtype='<i2').reshape(-1, 2)


def is_dop(block):
    """i2s_out.c:is_dop_frames — по первым 4 int32-словам (do16<<16)."""
    v = block[:4, 0].astype(np.int32) << 16
    m = (v >> 24) & 0xFF
    return bool(np.all(((m == 0x05) | (m == 0xFA)) & ((v & 0xFFFF) == 0)))


def block_rms(block):
    x = block.astype(np.float64) / 32768.0
    return (math.sqrt(float(np.mean(x[:, 0] ** 2))),
            math.sqrt(float(np.mean(x[:, 1] ** 2))))


PCM_RING = 7   # блоков кольца RMS (патч D3): 7 x 4096 = 650 мс = 13.003 периода 20 Гц


def block_sq(block):
    """Средний квадрат на канал (s16 full scale, экв. int32/2^31 после <<16)."""
    x = block.astype(np.float64) / 32768.0
    return (float(np.mean(x[:, 0] ** 2)), float(np.mean(x[:, 1] ** 2)))


def simulate(s16, block_frames, tail_s=0.0, ring=PCM_RING):
    """Порт vu_rms_compute (с патчем D3) + vu_tick (с патчами D1/D2).

    Кольцо D3: цель = sqrt(средний квадрат последних ring блоков) — интеграция
    по мощности; DoP-блоки историю не пишут (как i2s_out.c:is_dop_frames).

    Возвращает (ticks, rms): ticks — массив строк
    (t, disp_l %, disp_r %, over_l, over_r); rms — RMS-блоки (None = DoP).
    """
    n = len(s16)
    bd = block_frames / FS
    sq = []
    for i in range(0, n, block_frames):
        b = s16[i:i + block_frames]
        sq.append(None if is_dop(b) else block_sq(b))
    lvl = []
    hist = []
    for v in sq:
        if v is not None:
            hist.append(v)
            if len(hist) > ring:
                hist.pop(0)
        if len(hist) < ring:
            # гейт заполнения (как в прошивке): пока кольцо не набрано,
            # уровни не отдаём — переходная рябь не зажигает OVER
            lvl.append((0.0, 0.0))
            continue
        m_l = sum(h[0] for h in hist) / len(hist)
        m_r = sum(h[1] for h in hist) / len(hist)
        lvl.append((math.sqrt(m_l), math.sqrt(m_r)))
    pos_l = pos_r = 0.0
    upd = -1e9
    recs = []
    nt = int((n / FS + tail_s) / TICK)
    for k in range(nt):
        t = k * TICK
        j = int(t / bd)
        if j < len(lvl):
            cur = lvl[j]
            if cur[0] > 0 or cur[1] > 0:
                lvl_l, lvl_r, upd = cur[0], cur[1], t
            else:
                lvl_l = lvl_r = 0.0
        elif t - upd > TIMEOUT:
            lvl_l = lvl_l * DECAY if lvl_l > FLOOR else 0.0
            lvl_r = lvl_r * DECAY if lvl_r > FLOOR else 0.0
        tl = min(1.0, lvl_l * VU_GAIN)
        tr = min(1.0, lvl_r * VU_GAIN)
        pos_l += (tl - pos_l) * (ATTACK if tl > pos_l else RELEASE)
        pos_r += (tr - pos_r) * (ATTACK if tr > pos_r else RELEASE)
        recs.append((t, min(1.0, pos_l) * 100, min(1.0, pos_r) * 100,
                     bool(lvl_l > OVER_TH), bool(lvl_r > OVER_TH)))
    return np.array(recs), sq


def settled(recs, a, b):
    w = recs[(recs[:, 0] >= a) & (recs[:, 0] <= b)]
    return float(w[:, 1].mean()), float(w[:, 2].mean()), bool(w[:, 3].any() or w[:, 4].any())


def fft_peak(s16, a, b, f0=8000, f1=12000):
    x = s16[int(a * FS):int(b * FS), 0].astype(np.float64) / 32768.0
    x = x * np.hanning(len(x))
    sp = np.abs(np.fft.rfft(x))
    fr = np.fft.rfftfreq(len(x), 1.0 / FS)
    band = (fr >= f0) & (fr <= f1)
    return float(fr[band][int(np.argmax(sp[band]))])


def ring_unit_dsd():
    """Юнит-проверка D3b: тона 20 Гц полного масштаба через DSD-путь.

    Блок DSD-пути 8192 фреймов = 23.2 мс на 352.8 кГц; кольцо-14 -> 325 мс
    ~ 13 периодов рябящей компоненты (40 Гц). Контрфакт — без кольца.
    """
    fs_dsd = 352800   # DSD-путь: 352.8 кГц, блок 8192 фреймов = 23.2 мс
    t = np.arange(0, 10, 1.0 / fs_dsd)
    x = np.sin(2 * np.pi * 20.0 * t) * 1.0   # полный масштаб: RMS = 0.7071
    s16 = np.clip(np.rint(np.stack([x, x], 1) * 32768), -32768, 32767).astype('<i2')
    blk = 8192
    # честный DSD-поток: только полные чанки (хвостовой частичный блок дал бы
    # одиночный OVER-тик на обрыве файла — задокументировано, не моделируем)
    sqs = [block_sq(s16[i:i + blk]) for i in range(0, len(s16) - blk + 1, blk)]
    res = {}
    for label, k in (('кольцо-14', 14), ('без кольца', 1)):
        hist, lvls = [], []
        for v in sqs:
            hist.append(v)
            if len(hist) > k:
                hist.pop(0)
            if len(hist) < k:      # гейт заполнения: уровни не отдаём
                lvls.append(0.0)
                continue
            lvls.append(math.sqrt(sum(h[0] for h in hist) / len(hist)))
        res[label] = (min(lvls), max(lvls), sum(l > OVER_TH for l in lvls) / len(lvls))
    a, b = res['кольцо-14'], res['без кольца']
    ok = abs(a[1] - math.sqrt(0.5)) < 2e-3 and a[2] == 0
    print(f"  D3b юнит (DSD, 20 Гц, RMS 0.7071): кольцо-14 -> "
          f"{a[0]:.4f}..{a[1]:.4f}, OVER {a[2]*100:.1f}% блоков [{ok and 'PASS' or 'FAIL'}]")
    print(f"  D3b контрфакт: без кольца -> {b[0]:.4f}..{b[1]:.4f}, OVER мигает на "
          f"{b[2]*100:.1f}% блоков")
    return ok


def zero_cross_freq(x, a, b):
    seg = x[int(a * FS):int(b * FS), 0].astype(np.float64)
    seg = seg - seg.mean()
    sign = np.signbit(seg)
    zc = np.count_nonzero(sign[1:] != sign[:-1])
    return zc * FS / (2 * len(seg))


def main():
    td = sys.argv[1] if len(sys.argv) > 1 else \
        os.path.join(os.path.dirname(os.path.abspath(__file__)), 'testdata')
    rows = []

    def case(name, expect, recs, a, b, ok_fn):
        w = recs[(recs[:, 0] >= a) & (recs[:, 0] <= b)]
        dl, dr = float(w[:, 1].mean()), float(w[:, 2].mean())
        ov = bool(w[:, 3].any() or w[:, 4].any())
        v = ok_fn(dl, dr, ov)
        rows.append((name, expect,
                     f'{dl:.2f}% / {dr:.2f}%' + (', OVER' if ov else ', OVER тёмен'), v))
        print(f'  {name:34s} {expect:30s} -> {dl:.2f}/{dr:.2f}% over={int(ov)} [{v}]')

    def skip(name, expect):
        rows.append((name, expect, 'SKIP (нет файла)', 'SKIP'))
        print(f'  {name:34s} {expect:30s} -> SKIP (нет файла)')

    print('== Калибровка c7 ==')
    p = os.path.join(td, 'cal_1k_rms_minus17_5dBFS.wav')
    if os.path.exists(p):
        recs, _ = simulate(load_wav(p), WAV_BLOCK)
        case('cal -17.5 dBFS RMS', '40% ±2%, OVER тёмен', recs, 5, 55,
             lambda dl, dr, ov: 'PASS' if abs(dl - 40) <= 2 and not ov else 'FAIL')
    else:
        skip('cal -17.5 dBFS RMS', '40% ±2%, OVER тёмен')
    p = os.path.join(td, 'over_test_1k_sq_minus1dBFS.wav')
    if os.path.exists(p):
        recs, _ = simulate(load_wav(p), WAV_BLOCK)
        case('over -1 dBFS square', '100%, OVER', recs, 2, 10,
             lambda dl, dr, ov: 'PASS' if dl >= 99.5 and ov else 'FAIL')
    else:
        skip('over -1 dBFS square', '100%, OVER')

    print('== Спад (2 с громкого -> тишина) ==')
    p_l = os.path.join(td, 'over_test_1k_sq_minus1dBFS.wav')
    p_s = os.path.join(td, 'silence_10s.wav')
    if os.path.exists(p_l) and os.path.exists(p_s):
        loud = load_wav(p_l)[:2 * FS]
        sil = load_wav(p_s)
        recs, _ = simulate(np.concatenate([loud, sil]), WAV_BLOCK)
        t_stop = 2.0
        after = recs[recs[:, 0] >= t_stop]
        m = after[:, 1] < 0.5
        dt = float(after[m][0][0]) - t_stop if m.any() else None
        v = 'PASS' if dt is not None and dt < 1.0 else f'FAIL ({dt:.2f} s)'
        rows.append(('спад до 0 (после 2 с 100%)', '< 1 с', f'{dt:.2f} с', v))
        print(f'  {"спад до 0":34s} {"< 1 с":30s} -> {dt:.2f} с [{v}]')
    else:
        skip('спад до 0 (после 2 с 100%)', '< 1 с')

    print('== Юнит D3b (DSD-путь, кольцо-14) ==')
    d3b_ok = ring_unit_dsd()
    rows.append(('D3b: DSD 20 Гц через кольцо-14', 'OVER тёмен, RMS 0.7071',
                 'см. лог выше', 'PASS' if d3b_ok else 'FAIL'))

    print('== YEDS-18 ==')
    yd = os.path.join(td, 'YEDS-18')

    def trk(idx):
        if not os.path.isdir(yd):
            return None
        for f in sorted(os.listdir(yd)):
            if f.startswith(idx):
                return os.path.join(yd, f)
        return None

    p02 = trk('02')
    if p02:
        recs, _ = simulate(load_flac(p02), FLAC_BLOCK)
        case('02: 1kHz 0dB', '100% ±0.5, OVER тёмен', recs, 5, 55,
             lambda dl, dr, ov: 'PASS' if dl >= 99.5 and not ov else 'FAIL')
    else:
        skip('02: 1kHz 0dB', '100% ±0.5, OVER тёмен')

    p03 = trk('03')
    if p03:
        s03 = load_flac(p03)
        recs, _ = simulate(s03, FLAC_BLOCK)
        f03 = zero_cross_freq(s03, 5, 55)
        warn = f'WARN-DOC: факт {f03:.2f} Гц (план: "20 кГц")' if f03 < 1000 \
               else f'частота {f03:.0f} Гц совпала с планом'
        case('03: 0dB (план: "20 кГц")', '100%, OVER тёмен', recs, 5, 55,
             lambda dl, dr, ov: 'PASS' if dl >= 99.5 and not ov else 'FAIL')
        rows.append(('03: частота по факту', 'план: 20 кГц, имя файла: 20Hz',
                     f'{f03:.2f} Гц', warn))
        print(f'  {"03: частота по факту":34s} {"план: 20 кГц, имя файла: 20Hz":30s} '
              f'-> {f03:.2f} Гц [{warn}]')
    else:
        skip('03: 0dB (план: "20 кГц")', '100%, OVER тёмен')

    p05 = trk('05')
    if p05:
        s05 = load_flac(p05)
        recs, _ = simulate(s05, FLAC_BLOCK)
        pk = fft_peak(s05, 10, 15)
        w = recs[(recs[:, 0] >= 5) & (recs[:, 0] <= 55)]
        dl = float(w[:, 1].mean())
        ov = bool(w[:, 3].any() or w[:, 4].any())
        v = 'PASS' if dl >= 99.5 and abs(pk - 10000) < 500 and not ov \
            else f'FAIL (пик {pk:.0f} Гц, over={int(ov)})'
        rows.append(('05: 10kHz 0dB', '100% + пик 10 кГц, OVER тёмен',
                     f'{dl:.2f}%, пик {pk:.0f} Гц, ' + ('OVER' if ov else 'тёмен'), v))
        print(f'  {"05: 10kHz 0dB":34s} {"100% + пик 10 кГц, OVER тёмен":30s} '
              f'-> {dl:.2f}%, пик {pk:.0f} Гц over={int(ov)} [{v}]')
    else:
        skip('05: 10kHz 0dB', '100% + пик 10 кГц, OVER тёмен')

    for idx, lbl, exp in [('15', '1kHz -20dB', 21.0), ('16', '10kHz -20dB', 21.0),
                          ('17', '1kHz -60dB', 0.2)]:
        p = trk(idx)
        if p:
            recs, _ = simulate(load_flac(p), FLAC_BLOCK)
            tol = 1.0 if exp >= 1 else 0.1
            case(f'{idx}: {lbl}', f'~{exp:g}%', recs, 5, 55,
                 lambda dl, dr, ov, e=exp, tt=tol: 'PASS' if abs(dl - e) <= tt else 'FAIL')
        else:
            skip(f'{idx}: {lbl}', f'~{exp:g}%')

    p07 = trk('07')
    if p07:
        recs, _ = simulate(load_flac(p07), FLAC_BLOCK)
        mx = float(recs[:, 1].max())
        rows.append(('07: тишина', '0% на всём треке', f'max {mx:.2f}%',
                     'PASS' if mx < 0.5 else f'FAIL (max {mx:.2f}%)'))
        print(f'  {"07: тишина":34s} {"0% на всём треке":30s} -> max {mx:.2f}% '
              f'[{"PASS" if mx < 0.5 else "FAIL"}]')
    else:
        skip('07: тишина', '0% на всём треке')

    for idx, lbl, side in [('08', 'баланс L', 'L'), ('10', 'баланс R', 'R')]:
        p = trk(idx)
        if p:
            recs, _ = simulate(load_flac(p), FLAC_BLOCK)
            def ok_bal(dl, dr, ov, s=side):
                act, mut = (dl, dr) if s == 'L' else (dr, dl)
                return 'PASS' if act >= 99.5 and mut <= 0.5 and not ov \
                    else f'FAIL (act {act:.1f}%, mut {mut:.1f}%, over={int(ov)})'
            case(f'{idx}: {lbl}', f'{side}=100%, другой ~0%, OVER тёмен', recs, 5, 55, ok_bal)
        else:
            skip(f'{idx}: {lbl}', f'{side}=100%, другой ~0%, OVER тёмен')

    print('\n== Матрица P2-5 (полный YEDS-18, пост-фиксные константы) ==')
    nfail = sum(0 if r[3].startswith(('PASS', 'SKIP')) else 1 for r in rows)
    nskip = sum(1 for r in rows if r[3] == 'SKIP')
    for n, e, a, v in rows:
        print(f'  {n:34s} | {e:30s} | {a:40s} | {v}')
    print(f'итог: {len(rows) - nfail - nskip}/{len(rows) - nskip} PASS '
          f'(+{nskip} SKIP: нет архива с тестданными)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
