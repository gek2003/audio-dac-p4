Как выпустить новую версию

Перед тегом — два гейта (иначе не тегаем):
1) Сборка зелёная: idf.py build без ошибок линковки. Проверка 04.12: если
   линкер пишет undefined reference to vu_dsd_init / vu_dsd_pause /
   vu_dsd_feed_pair — в main/CMakeLists.txt не добавлен vu_dsd.c в SRCS
   (секция «VU-метры»); файл vu_dsd.c должен лежать в main/.
2) Хост-бенч зелёный:
   gcc -O2 -o /tmp/bench_vu tools/bench_vu_dsd.c main/vu_dsd.c \
       -Imain -Itools/bench_stubs -Imain -lm
   /tmp/bench_vu   # ожидание: тест 2 ровно 0.8913, тишина 0.0000;
   /tmp/bench_vu head50_fixed.dff  # медиана ~40%, пики до ~94%, OVER тёмен

Состав релизного коммита (проверить по списку):
  main/vu_dsd.c, main/vu_dsd.h              — новый модуль P2-6
  main/dsd_dec.c                            — хуки: include, init/feed_pair/pause
  main/CMakeLists.txt                       — vu_dsd.c в SRCS («VU-метры»)
  tools/bench_vu_dsd.c, tools/bench_stubs/* — хост-бенч (5/5 PASS)
  docs/code_review_plan.md                  — P2-6, факт-кейс Super Hity,
                                              калибровка полосы, таблица E
  HANDOFF_brief.md                          — дата 04.12, факт по треку 01,
                                              P2-6 в открытых задачах
  README.md                                 — ограничения VU на DSD актуализированы
  tools/dsd_trimmer.py, tools/dst_walk.py   — улучшения 04.12 (если ещё не
                                              закоммичены — войдут этим коммитом)
Носитель head50_fixed.dff (50 МБ, трек 01 Super Hity, DSD256) в git не входит.

Шаг 1. Закоммитить работу (в VS Code: Source Control → ввести сообщение → Commit):

git add .
git commit -m "3.12 — p4h: P2-6 VU-метры на DSD-трактах (DoP/native), хост-бенч, план/HANDOFF/README синхронизированы"

Шаг 2. Поставить тег и отправить его:

git tag -a v3.12-p4h -m "Release v3.12-p4h"
git push origin main --follow-tags

Флаг --follow-tags отправит и main, и аннотированные теги одной командой — отдельный push --tags больше не нужен.

Шаг 3. Создать релиз на GitHub:

Репозиторий → вкладка Releases → Draft a new release
Choose a tag → вписать v3.12-p4h — тег уже есть, GitHub его подхватит
Release title: v3.12-p4h
Describe this release: (шаблон ниже)
Кнопка Publish release
Готово: main движется сам (шаги 1–2).

Шаблон описания релиза для GitHub:
v3.12-p4h (04.12.2026) — P2-6: VU-метры оживают на DSD-трактах.
- Новый модуль vu_dsd: интегратор-бокскар на сырых DSD-байтах, единая точка
  измерения до упаковки DoP-маркеров; окно dsd_rate/44100, каскад из двух
  бокскаров, кольцо RMS ~45 мс, эмиссия 30 Гц; на DSD256 CPU ~0.9%.
- dsd_dec.c: хуки в dsd_read_dop (DoP) и dsd_read_raw (native), сброс по
  паузе — OVER не мигает; двойной счёт исключён.
- Калибровка: стрелка меряет НЧ-полосу (первый ноль окна ~5.5 кГц на DSD256);
  20-кГц RMS и показание стрелки — разные полосы, обе цифры честные.
- tools: dsd_trimmer.py (защита от «нечестного куска»), dst_walk.py (честный
  CMPR, имена ставок DSD64..512), bench_vu_dsd.c (5/5 PASS).
Ожидание на железе: медиана громкой части ~40%, вспышки на ударах до ~94%;
OVER тёмен на этом мастере (пик −5.8 dBFS).
Как обновить: прошить через OTA (POST /api/ota) или idf.py -p COM5 flash
monitor; откат — на предыдущий релиз v3.12-p4g.

Тег ставим на коммит до пуша — тогда не возникает ситуации «тег локально есть, а на GitHub он другой».
Не удаляем теги с GitHub.
Рабочую работу ведём в ветке (dsd_p4e_patch), а main и теги трогаем только в момент релиза — тогда main всегда будет соответствовать последнему релизу.
