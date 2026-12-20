import numpy as np
from PIL import Image

SRC = 'image.png'
X0, Y0, W, H = 10, 7, 420, 214      # кроп левого экрана
BAR, LINE = range(120, 132), range(133, 138)      # полоса / тонкая линия (orig)
BIGD, ZERO, PEAK = range(86, 103), range(138, 154), range(196, 211)

A = np.asarray(Image.open(SRC).convert('RGB')).astype(np.float64)
c = A[Y0:Y0+H, X0:X0+W].copy()
g = c.mean(axis=2)
xc = 0.783 * (np.arange(H) + Y0) + 4.7 - X0     # линия стрелки, коорд. кропа
HALF = 8
mask = np.zeros((H, W), bool)
for y in range(H):
    mask[y, max(int(xc[y]-HALF), 0): min(int(xc[y]+HALF)+1, W)] = True

def med(y, x0, x1):
    xs = [x for x in range(x0, x1) if not mask[y, x]]
    return float(np.median(g[y, xs])) if xs else 200.0

bg = float(np.median(g[150:, 5:35]))
print('bg =', round(bg, 1))

# 1) полоса и тонкая линия: коридор -> цвет элемента
for y in list(BAR) + list(LINE):
    y_ = y - Y0
    lo, hi = (55, 408) if y in BAR else (60, 405)
    v = med(y_, 150, 300)
    for x in np.where(mask[y_])[0]:
        if lo <= x + X0 <= hi: c[y_, x] = v

# 2) большие цифры: слева от глифа — фон, на глифе — прижать вспышку стрелки
for y in BIGD:
    for x in np.where(mask[y - Y0])[0]:
        if x < 69: c[y - Y0, x] = bg
        elif c[y - Y0, x] > 170: c[y - Y0, x] = 150.0

# 3) общий проход по коридору: фон заливкой, иначе интерполяция
skip = {y - Y0 for y in list(BAR) + list(LINE) + list(BIGD) + list(ZERO) + list(PEAK)}
for y in range(H):
    if y in skip: continue
    xs = np.where(mask[y])[0]
    if not len(xs): continue
    xl, xr = xs[0] - 1, xs[-1] + 1
    v0 = g[y, xl] if xl >= 0 else bg
    v1 = g[y, xr] if xr < W else bg
    if v0 < 45 and v1 < 45:
        for x in xs: c[y, x] = bg
    else:
        for x in xs:
            t = (x - xl) / max(xr - xl, 1)
            c[y, x] = v0 + (v1 - v0) * t

# 4) малый «0»: чистый глиф из «0.1»
scols = [x for x in range(180, 194) if (g[132:140, x] > 140).any()]
src_left = min(scols) if scols else 184
dcols = [x for x in range(96, 112) if (g[140:146, x] > 140).any()]
dst_left = (min(dcols) if dcols else 107)
off = dst_left - src_left
print('src_left =', src_left, ' dst_left =', dst_left, ' off =', off)
for dy in range(134 - Y0, 154 - Y0):
    for dx in range(11):
        c[dy, dst_left - 1 - X0 + dx] = A[Y0+dy, src_left - 1 + dx]
bx0, bx1 = dst_left - 1 - X0, dst_left - X0 + 10
for y in ZERO:
    for x in np.where(mask[y - Y0])[0]:
        if not (bx0 <= x < bx1): c[y - Y0, x] = bg

# 5) «P» из PEAK: штрих продолжаем вниз, остальное коридора — фон
stem = np.array([np.mean(g[199-Y0:202-Y0, 169-X0+j]) for j in range(4)])
bowl = np.array([g[198-Y0, 173-X0+j] for j in range(4)])
for y in PEAK:
    y_ = y - Y0
    for x in np.where(mask[y_])[0]:
        xo = x + X0
        if y <= 198 or xo <= 168: c[y_, x] = bg
        elif xo <= 172:
            c[y_, x] = stem[xo - 169] if 199 <= y <= 206 else bg
        elif xo <= 176:
            c[y_, x] = bowl[xo - 173] if 199 <= y <= 202 else bg
        else: c[y_, x] = bg

# 6) уровни: шум -> чёрный, полоса -> белое (по каналам, красная зона остаётся красной)
out = (np.clip((c - 45.0) / (200.0 - 45.0), 0, 1) * 255).astype(np.uint8)
Image.fromarray(out).resize((W*2, H*2), Image.NEAREST).save('vu_scale_preview.png')

argb = np.zeros((H, W, 4), np.uint8)
argb[:, :, 0], argb[:, :, 1], argb[:, :, 2], argb[:, :, 3] = out[:,:,2], out[:,:,1], out[:,:,0], 255
with open('vu_scale_img.c', 'w') as f:
    f.write('#include "lvgl.h"\n\nstatic const uint8_t vu_scale_data[] = {\n')
    flat = argb.reshape(-1)
    for i in range(0, len(flat), 48):
        f.write('  ' + ','.join(map(str, flat[i:i+48])) + ',\n')
    f.write('};\n\nconst lv_image_dsc_t vu_scale_img = {\n')
    f.write('  .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, '
            '.w = %d, .h = %d, .stride = %d},\n' % (W, H, W*4))
    f.write('  .data_size = sizeof(vu_scale_data),\n  .data = (const uint8_t *)vu_scale_data,\n};\n')
print('OK: vu_scale_img.c + vu_scale_preview.png')
