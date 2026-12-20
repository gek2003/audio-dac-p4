# -*- coding: utf-8 -*-
# Сборка vu_scale_img.c из донорского фото Accuphase A-48S (1360x369).
# Запуск: python build_vu_asset.py a48s.png
#  1) чистка иглы левого канала (бар/волосок - интерполяцией, фон - заливкой)
#  2) блок x408..505, y130..214 пересаживается с правой панели (шов у «200»)
#  3) тик «-inf»: пересадка формы с тика «+3» (перекраска в крем), луч s=+0.922
#  4) нижний тик «0»: пересадка с нижнего тика «200» (луч s=+0.9246)
#  5) нижняя цифра «0»: трансплантат с последнего нуля «200»
#  6) резкость: unsharp mask по яркости (amount 0.9, sigma 1.0)
#  7) экспорт vu_scale_img.c (ARGB8888) + превью x2 + перепаковка архива
import sys, io, zipfile, re
import numpy as np
from PIL import Image
from scipy.ndimage import gaussian_filter

DONOR = sys.argv[1] if len(sys.argv) > 1 else 'a48s.png'
A = np.asarray(Image.open(DONOR).convert('RGB')).astype(float)
if A.shape[0] < 300 or A.shape[1] < 1200:
    print('ВНИМАНИЕ: донор %dx%d - ожидалось 1360x369' % (A.shape[1], A.shape[0]))
g = A.mean(2)
S, C = 0.9602, 14.21          # игла левого канала: x = S*y + C
PIV = (328.0, 331.0)          # пивот веера тиков (ориг. коорд.)
XL, XR, YT, YB = 79, 564, 64, 295   # кроп окна левой панели -> 486x232
BG = np.array([3., 3., 3.])
out = A.copy()

def medcol(px): return np.median(px.reshape(-1, 3), 0)

TICK = medcol(A[148:160, 242:250][g[148:160, 242:250] > 100])
HAIR = np.median(A[166, 200:250], 0)
print('TICK', TICK.round(1), 'HAIR', HAIR.round(1))

# --- 1) коридор иглы: стираем яркое, фон не трогаем (бар и волосок отдельно) ---
for y in range(143, 271):
    if 164 <= y <= 178: continue
    xc = S*y + C
    for x in range(max(int(xc-5), 82), min(int(xc+6), 562)):
        if g[y, x] > 60: out[y, x] = BG

# --- бар: горизонтальная интерполяция через след иглы ---
for y in range(172, 179):
    xc = S*y + C
    a, b = int(xc-7), int(xc+8)
    v0, v1 = A[y, a-2], A[y, b+2]
    for x in range(a-1, b+2):
        t = (x-(a-2))/max(b+2-(a-2), 1)
        out[y, x] = v0 + (v1-v0)*t

# --- волосковая линия: левый сегмент до разрыва (правее дорисует пересадка) ---
for y in range(165, 168):
    for x in range(166, 175):
        out[y, x] = HAIR

# --- 2) блок у «200»: целиком с правой панели ---
best = None
ref = g[130:214, 408:506]
for dy in range(-4, 5):
    for dx in range(690, 760):
        sub = g[130+dy:214+dy, 408+dx:506+dx]
        if sub.shape != ref.shape: continue
        e = ((sub-ref)**2).mean()
        if best is None or e < best[0]: best = (e, dx, dy)
DX, DY = best[1], best[2]
print('офсет правой панели: dx=%d dy=%d mse=%.1f' % (DX, DY, best[0]))
out[130:214, 408:506] = A[130+DY:214+DY, 408+DX:506+DX]

# --- 3) тик «-inf»: пиксели тика «+3» -> луч s=+0.922, перекраска в крем ---
r_, g_, b_ = A[:,:,0], A[:,:,1], A[:,:,2]
red = (r_ - g_ > 45) & (r_ > 110)
ys, xs = np.where(red[138:172, 468:498]); ys += 138; xs += 468
s3 = -0.8242                          # луч тика «+3»: x = 328 + s3*(y-331)
ST = 0.9220                           # луч тика «-inf»
TL = float(np.linalg.norm(TICK))
for yy, xx in zip(ys, xs):
    src_off = xx - (PIV[0] + s3*(yy - PIV[1]))
    xt = PIV[0] + ST*(yy - PIV[1]) + src_off
    lum = float(A[yy, xx].mean())
    col = TICK * (lum / max(TL, 1.0)) if lum > 25 else BG
    xi = int(round(xt))
    if 82 <= xi < 562: out[yy, xi] = col
print('тик «-inf»: пересажено пикселей:', len(ys))

# --- 4) нижний тик «0»: пересадка с нижнего тика «200» ---
ys, xs = np.where(g[178:196, 442:460] > 100); ys += 178; xs += 442
s2k = 0.8913                          # луч нижнего тика «200»
SL = 0.9246                           # луч нижнего тика «0»
for yy, xx in zip(ys, xs):
    src_off = xx - (PIV[0] + s2k*(yy - PIV[1]))
    xt = PIV[0] + SL*(yy - PIV[1]) + src_off
    out[yy, int(round(xt))] = A[yy, xx]
print('нижний тик «0»: пересажено пикселей:', len(ys))

# --- 5) нижняя цифра «0»: трансплантат с последнего нуля «200» ---
g2 = out.mean(2)
ys0, ys1 = 194, 206
m = (g2[ys0:ys1, 410:460] > 60).any(0)
xs = np.where(m)[0] + 410
glyphs = [(int(a[0]), int(a[-1])) for a in np.split(xs, np.where(np.diff(xs) > 2)[0]+1)]
print('глифы «200»:', glyphs)
don = glyphs[-1]
out[194:206, 196:216] = BG
dx = 202 - don[0]
for yy in range(ys0, ys1):
    for xx in range(don[0], don[1]+1):
        out[yy, xx+dx] = out[yy, xx] if False else A[yy, xx]
# (донор берём из уже очищенной правой зоны - в out она чистая)
for yy in range(ys0, ys1):
    for xx in range(don[0], don[1]+1):
        out[yy, xx+dx] = out[yy, xx]

# --- 6) контроль остатков иглы ---
bad = []
for y in range(143, 271):
    if 164 <= y <= 178: continue
    xc = S*y + C
    th = 90 if y < 210 else 72
    for x in range(max(int(xc-4), 82), min(int(xc+5), 562)):
        if g[y, x] > th: bad.append((y, x, int(g[y, x])))
print('остатки иглы:', bad[:10], 'всего', len(bad))

# --- 7) кроп, резкость, экспорт ---
crop = out[YT:YB+1, XL:XR+1].copy()
lum = crop.mean(2)
blur = gaussian_filter(lum, 1.0)
lum2 = np.clip(lum + 0.9*(lum - blur), 0, 255)
gain = np.where(lum > 1, lum2/np.maximum(lum, 1.0), 1.0)
crop *= gain[..., None]
crop = np.clip(crop, 0, 255).astype(np.uint8)
ch, cw = crop.shape[:2]
Image.fromarray(crop).resize((cw*2, ch*2), Image.NEAREST).save('vu_scale_preview.png')

argb = np.zeros((ch, cw, 4), np.uint8)
argb[:,:,0], argb[:,:,1], argb[:,:,2], argb[:,:,3] = crop[:,:,2], crop[:,:,1], crop[:,:,0], 255
with open('vu_scale_img.c', 'w') as f:
    f.write('/* Автогенерация: шкала Accuphase A-48S, %dx%d, ARGB8888 (B,G,R,A).\n'
            ' * Бар y=108..114 (центр 111), волосок y=101..103,\n'
            ' * красная зона x=354..400, ход кончика стрелки x=105..402. */\n' % (cw, ch))
    f.write('#include "lvgl.h"\n\nstatic const uint8_t vu_scale_map[] = {\n')
    flat = argb.reshape(-1)
    for i in range(0, len(flat), 48):
        f.write('  ' + ','.join(map(str, flat[i:i+48])) + ',\n')
    f.write('};\n\nconst lv_image_dsc_t vu_scale_img = {\n')
    f.write('    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, '
            '.w = %d, .h = %d, .stride = %d},\n' % (cw, ch, cw*4))
    f.write('    .data_size = sizeof(vu_scale_map),\n    .data = vu_scale_map,\n};\n')
print('OK: vu_scale_img.c %dx%d + vu_scale_preview.png' % (cw, ch))

# --- 8) перепаковка архива: новые vu_scale_img.c и vu_meter.c ---
zin = zipfile.ZipFile(io.BytesIO(open('main.zip.txt','rb').read()))
vm = zin.read('main/vu_meter.c').decode('utf-8', 'replace')
vm = re.sub(r'(#define VU_BAR_ASSET_Y\s+)119', r'\g<1>111', vm)
vm = re.sub(r'(#define VU_X0_ASSET\s+)52\b',  r'\g<1>105', vm)
vm = re.sub(r'(#define VU_X1_ASSET\s+)395\b', r'\g<1>402', vm)
with zipfile.ZipFile('vu_main_patched.zip', 'w', zipfile.ZIP_DEFLATED) as zo:
    for n in zin.namelist():
        if n == 'main/vu_scale_img.c':
            zo.writestr(n, open('vu_scale_img.c', 'rb').read())
        elif n == 'main/vu_meter.c':
            zo.writestr(n, vm.encode('utf-8'))
        else:
            zo.writestr(n, zin.read(n))
print('OK: vu_main_patched.zip')
