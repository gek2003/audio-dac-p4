import numpy as np
from PIL import Image

A = np.asarray(Image.open('image.png').convert('RGB')).astype(np.float64)
H, W = A.shape[:2]
g = A.mean(2)

# --- рамка ---
cp, rp = (g > 55).sum(0), (g > 55).sum(1)
vc = [x for x in range(W) if cp[x] > H*0.6]
hr = [y for y in range(H) if rp[y] > W*0.6]
XL = max(x for x in vc if x < W//2) + 2 if vc else 9
XR = min(x for x in vc if x > W//2) - 1 if vc else 488
YB = max(hr) - 1 if hr else 233
YT = min(hr) + 1 if hr and min(hr) < 20 else 5
print('crop:', XL, '..', XR, ',', YT, '..', YB, '=>', XR-XL+1, 'x', YB-YT+1)

NK, NC = 0.956, -1.12          # линия стрелки
bg = np.median(A[200:230, 80:200].reshape(-1,3), 0)
out = A.copy()

for y in range(68, YB+1):
    x = NK*y + NC
    lo, hi = max(int(x)-4, 0), min(int(x)+5, W)
    if 113 <= y <= 119:        # бар: горизонтальная интерполяция (сохраняет градиент)
        v0, v1 = A[y, lo-1], A[y, hi]
        for xx in range(lo, hi):
            out[y, xx] = v0 + (v1-v0)*(xx-(lo-1))/max(hi-(lo-1), 1)
    elif y in (107, 108):      # волосковая линия: продлеваем влево
        out[y, lo:hi] = A[y, lo-1]
    else:
        out[y, lo:hi] = bg

# --- «∞»: зеркалим правую половину на левую (глиф симметричен, центр x=77) ---
for y in range(69, 86):
    for x in range(78, 89):
        out[y, int(round(154 - x))] = A[y, x]

# --- перерисовка тика «−∞» и нижнего тика «0» ---
tc = np.median(A[94:102, 171:175].reshape(-1,3), 0)   # цвет чистого тика
def tick(img, x0, y0, x1, y1, w, col):
    n = int(max(abs(x1-x0), abs(y1-y0))*2) + 1
    for i in range(n+1):
        t = i/n
        xi, yi = int(round(x0+(x1-x0)*t)), int(round(y0+(y1-y0)*t))
        img[yi, xi-w//2:xi+w//2+1] = col
tick(out, 83, 88, 98.4, 107, 3, tc)        # тик «−∞» (мажор, как соседи)
tick(out, 117.5, 123, 125.5, 133.5, 3, tc) # нижний тик «0»

# --- первый нижний «0»: чистый глиф из «0.001» ---
out[135:147, 126:141] = bg
out[136:146, 130:137] = A[136:146, 149:156]

# --- красная зона: точный замер ---
r_, g_, b_ = out[:,:,0], out[:,:,1], out[:,:,2]
red = (r_ - g_ > 45) & (r_ > 110)
print('--- red map y 106..124 ---')
for y in range(106, 125):
    xs = np.where(red[y])[0]
    if len(xs):
        s = np.split(xs, np.where(np.diff(xs) > 4)[0]+1)
        print(y, [(int(a[0]), int(a[-1])) for a in s])
rbar = red[114:119].sum(0) > 0
xs = np.where(rbar)[0]
print('RED in bar:', xs.min(), '..', xs.max())

# --- экспорт ---
crop = np.clip(out[YT:YB+1, XL:XR+1], 0, 255).astype(np.uint8)
ch, cw = crop.shape[:2]
Image.fromarray(crop).resize((cw*2, ch*2), Image.NEAREST).save('vu_scale_preview.png')
argb = np.zeros((ch, cw, 4), np.uint8)
argb[:,:,0], argb[:,:,1], argb[:,:,2], argb[:,:,3] = crop[:,:,2], crop[:,:,1], crop[:,:,0], 255
with open('vu_scale_img.c', 'w') as f:
    f.write('#include "lvgl.h"\n\nstatic const uint8_t vu_scale_data[] = {\n')
    flat = argb.reshape(-1)
    for i in range(0, len(flat), 48):
        f.write('  ' + ','.join(map(str, flat[i:i+48])) + ',\n')
    f.write('};\n\nconst lv_image_dsc_t vu_scale_img = {\n')
    f.write(f'  .header = {{.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = {cw}, .h = {ch}, .stride = {cw*4}}},\n')
    f.write('  .data_size = sizeof(vu_scale_data),\n  .data = (const uint8_t *)vu_scale_data,\n};\n')
print('OK:', cw, 'x', ch)
print('VU_BAR_Y(asset) =', 116 - YT)
print('ticks x(asset):', {db: round(xt-XL,1) for db, xt in
      [('-INF',98.4),('50',127.2),('40',176.9),('30',221.9),('20',262.6),('10',304.1),('5',333.2),('0',367.2)]})
print('needle pivot(asset):', round(249-XL,1), round(274-YT,1))
