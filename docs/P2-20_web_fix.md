# P2-20 — фикс веб-пульта: GO молчал (SyntaxError в PAGE_HTML)

## Симптом
Кнопка GO на http://<ip платы>/ не отправляет команду. В консоли браузера:
- `Uncaught SyntaxError: Unexpected token 'function'` (при загрузке страницы);
- `Uncaught ReferenceError: playUrl is not defined at HTMLButtonElement.onclick`.

Из-за падения парсера весь инлайн-скрипт не исполняется — `playUrl` не определяется,
REST-вызовы (`/api/src`, `/api/status` и пр.) не уходят. Лог платы подтверждает:
после GO нет ни одного запроса от браузера (только `favicon.ico 404`).

## Причина
Два пропущенных знака `;` в однострочном минифицированном скрипте
`tools/web_page.html` (и, как следствие, в автогенерированном `main/web_root.h`):

1. После `$('bar').addEventListener('click', ...)` нет `;` перед `function tick(){`
   → `Unexpected token 'function'` (самая ранняя точка падения).
2. После `j.items.forEach(...)` нет `;` перед `const got=` → `Unexpected token 'const'`
   (проявилась бы после исправления п.1).

## Правки
- `tools/web_page.html`: две вставки `;`
  (`...then(tick)})});function tick(){` и `el.appendChild(li)});const got=`).
- `main/web_root.h`: перегенерирован `tools/gen_web_root.py` (байт-в-байт согласован
  с новой страницей).

## Проверка
- Скан стыков операторов: настоящих ошибок не осталось (остальные `)return` — легитимны).
- Браузер: страница открывается без ошибок в Console, GO шлёт `POST /api/src?u=...`,
  плата играет поток. Проверить на железе после перепрошивки.

## Воспроизведение фикса
1. Распаковать содержимое оверлея в корень репозитория с заменой.
2. `idf.py -p COM4 build flash monitor`.
3. Открыть `http://<ip>/`, F12 → Console — ошибок быть не должно; вставить URL трека и GO.
