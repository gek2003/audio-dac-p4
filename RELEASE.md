Как выпустить новую версию

Перед тегом — два гейта (иначе не тегаем):
1) Сборка зелёная: idf.py build без ошибок линковки. Проверка 05.12: если
   линкер пишет undefined reference to vu_dsd_init / vu_dsd_pause /
   vu_dsd_feed_pair — в main/CMakeLists.txt не добавлен vu_dsd.c в SRCS
   (секция «VU-метры»); файл vu_dsd.c должен лежать в main/.
2) Хост-бенч зелёный (bench v4):
   gcc -O2 -Wall -Wextra -o /tmp/bench_vu main/bench_vu_dsd.c main/vu_dsd.c \
       -Imain -Itools/bench_stubs -lm
   /tmp/bench_vu tools/testdata/synth_dsd64.dff    # ожидание: PASS=15 FAIL=0
       # медианы 37.9% → 88.8%, честный МАКС 89.0%
   /tmp/bench_vu tools/testdata/dst-64fs44-2ch.dff # ожидание: PASS=13 FAIL=0
       # кейс 4 — graceful skip (DST-кодирование)
   /tmp/bench_vu head50_fixed.dff  # локально (файла в git нет): честный МАКС ~90–95%

Состав релизного коммита (проверить по списку):
  main/vu_dsd.c, main/vu_dsd.h              — новый модуль P2-6
  main/dsd_dec.c                            — хуки: include, init/feed_pair/pause
  main/CMakeLists.txt                       — vu_dsd.c в SRCS («VU-метры»)
  main/bench_vu_dsd.c (v4), tools/bench_stubs/* — хост-бенч (PASS=15/13)
  tools/testdata/synth_dsd64.dff           — фикстура бенча v4 (plain DSD64)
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
git commit -m "3.12 — p4i: bench v4 (честный МАКС, ставка из PROP, DST-skip), mono-фикс vu_dsd, фикстура synth_dsd64, план/HANDOFF синхронизированы"

Шаг 2. Поставить тег и отправить его:

git tag -a v3.12-p4i -m "Release v3.12-p4i"
git push origin main --follow-tags

Флаг --follow-tags отправит и main, и аннотированные теги одной командой — отдельный push --tags больше не нужен.

Шаг 3. Создать релиз на GitHub:

Репозиторий → вкладка Releases → Draft a new release
Choose a tag → вписать v3.12-p4i — тег уже есть, GitHub его подхватит
Release title: v3.12-p4i
Describe this release: (шаблон ниже)
Кнопка Publish release
Готово: main движется сам (шаги 1–2).

Шаблон описания релиза для GitHub:
v3.12-p4i (05.12.2026) — bench v4 и mono-фикс VU на DSD.
- bench_vu_dsd.c v4: кейс 4 меряет честный МАКС эмиссий (в v3 печаталась
  последняя — цифра «94.3%» была артефактом); ставка носителя берётся из
  PROP (FS), матрица DSD64–512 в одном прогоне; DST-носители — graceful
  skip, а не обрыв батареи; кейсы 6–8 (матрица ставок / моно / LSB-first).
  Сборка -Wall -Wextra — ноль предупреждений.
- vu_dsd.c: mono-фикс — при одном канале правый не пушится в кольцо
  (иначе писал в чужой слот по уже сдвинутой позиции), уровень
  зеркалится в правый канал UI.
- tools: синтетическая фикстура synth_dsd64.dff (16 с DSD64: тишина
  −17.5 dBFS → громко ×2.344) — детерминированный тест переключения
  громкости для кейса 4.
- Прогон: synth PASS=15 FAIL=0 (медианы 37.9% → 88.8%, МАКС 89.0%),
  DST-фикстура PASS=13 FAIL=0. Факты t02 (медиана 44.4%, МАКС 66.9%)
  подтверждены бенчем v4.
Ожидание на железе: медиана громкой части ~40% (t01), пики до ~90–95%;
t02: медиана ~44%, пики до ~67%; OVER тёмен на этом мастере (пик −5.8 dBFS).
Заменяет тег v3.12-p4h (в нём bench v3 — без mono-фикса и честного МАКСа).
Как обновить: прошить через OTA (POST /api/ota) или idf.py -p COM5 flash
monitor; откат — на предыдущий релиз v3.12-p4h.

Тег ставим на коммит до пуша — тогда не возникает ситуации «тег локально есть, а на GitHub он другой».
Не удаляем теги с GitHub.
Рабочую работу ведём в ветке (dsd_p4e_patch), а main и теги трогаем только в момент релиза — тогда main всегда будет соответствовать последнему релизу.
