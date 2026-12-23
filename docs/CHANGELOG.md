# CHANGELOG / Release Notes — opcda-tunnel v1.1.3

## v1.1.3 — производительность обхода дерева и диагностика кадра

### Симптом на стенде

```
Browsed 16037 tags (hierarchy=yes, leaves=249661, branches=4,
        duplicate ItemIDs=233624, flat-only=8189)
Failed to send browse response
```

Обход занял ~26 с; клиент за это время отключился, и отправка кадра не удалась.

### Причина

Zond2006 при `OPC_LEAF` из каждого узла возвращает практически всю свою
таблицу листьев (не только прямых потомков). Старый код вызывал `GetItemID()`
для каждого имени до дедупликации: 249 661 вызов при 16 037 уникальных тегах.
Сервер 26 секунд не читал сокет, клиент тем временем отваливался — кадр уже
некому было отправлять.

### Исправлено

- **Дедупликация имени до `GetItemID()`.** Внутри одного узла точные повторы
  отбрасываются по wide-имени; на Zond это убрало ~110 тыс. лишних вызовов.
- **Ранняя остановка спуска.** Если узел вернул имена, но ни одного нового
  тега, его поддерево уже было получено более широким обходом — рекурсия не
  продолжается.
- **Плоский обход первым + иерархия как дополнение.** На Zond плоский и
  иерархический наборы не пересекаются (8189 + 7848 = 16037), поэтому одного
  режима недостаточно; вместе они дают полный список.
- **Бюджет 200 000 имён** на иерархический обход с предупреждением
  `hierarchyAborted` вместо тихого зависания.
- **Диагностика:** `Browsed ... in N ms (flat=..., hierarchy added=..., names=...,
  duplicate names=..., branches=..., ...)`; перед отправкой —
  `Sending browse response: N tags, M bytes`; при ошибке —
  `send frame type=3 failed: socket error=<WSA>, payload=<bytes>`.
  Клиент логирует `recv frame failed: socket error=<WSA>`.
- **Таймаут сокета не является ошибкой:** `TunnelSendAll`/`TunnelRecvAll`
  уже повторяют `WSAETIMEDOUT`/`WSAEWOULDBLOCK`, несовпадения длины кадра
  отлавливаются `TunnelRecvFrame`.

### Проверено

Offline-тест с mock `IOPCBrowseServerAddressSpace`, воспроизводящим Zond
(каждый узел отдаёт те же 7848 листьев по 8 раз, плюс 8189 flat-only):

```
flat=8189 total=16037 names=23885 dupNames=109872 dupIds=7848 branches=2 aborted=0
TEST PASSED
```

То есть вместо 249 661 обращения — 23 885, все 16 037 тегов сохранены,
ранняя остановка сработала на втором уровне.

### Бинарники

| Файл | SHA256 |
|------|--------|
| `TunnelServer.exe` | `7ce1734d4f8c19eac8fea37dc55c035774091853de99fe1d2f264e88e919903b` |
| `TunnelClient.exe` | `de3348d81d3944f3734ec3a99625468e9766d30f9f8ebab6adca168a406ffca2` |
| `TunnelSetup.exe` | `98bb97d51745d9749874fa3cf5f7316e3cc3887fbd09ff41ad3a62be6c580ede` (без изменений) |

`check_w2k_compat.py`: PASSED (PE32/i386, подсистема 5.00).

### Если `Failed to send browse response` повторится

Теперь в логе будет точная причина:

```
send frame type=3 failed: socket error=10054, payload=1048576 bytes
```

- `10054` (WSAECONNRESET) — клиент закрыл соединение раньше отправки;
  смотрите `TunnelClient.log` (`recv frame failed` / `Disconnected`).
- `10060`/`10061` — таймаут/отказ, проверьте сеть и брандмауэр.
- `payload` покажет фактический размер кадра; при 16 тыс. тегов это ~1 МБ,
  до лимита `TUNNEL_MAX_PAYLOAD` (64 МБ) далеко.

---

## v1.1.2 — иерархия тегов, дедупликация веток, displayName vs fullItemId

### Исправлено

- **Дубликаты веток в `Available Tags`.** LightOPC строил дерево из строк полных
  ItemID и сравнивал имена через `_wcsicmp`, который на W2K/MSVCRT в C-locale не
  сворачивает кириллицу. Пары «М»/«м», хвостовые пробелы, NBSP и двойные пробелы
  давали два визуально одинаковых узла. Теперь TunnelClient строит собственное дерево:
  сегменты нормализуются (trim + collapse пробелов + fold регистра для ASCII,
  кириллицы и греческого), ветки дедуплицируются по folded-ключу.
- **Потеря тегов 7832 вместо 7848.** `loAddRealTagW()` при совпадении имени без учёта
  регистра возвращает `EEXIST`, а старый код удалял запись и не подписывался на тег.
  Теперь при коллизии к отображаемому листу добавляется суффикс ` (2)`, ` (3)`:
  все уникальные ItemID регистрируются и попадают в подписку. На синтетическом наборе
  7848 тегов (16 кириллических пар регистр/пробел): `registered 7848, 0 failed`,
  подписка 7848, время обработки ~3 с, working set ~27 МБ.
- **Склеенный префикс в `Available Tags`.** В структуре тега жёстко разделены
  `displayName` (короткий сегмент, имя тега в LightOPC) и `fullItemId` (исходный
  ItemID). `IOPCBrowseServerAddressSpace` отдаёт имена относительно текущей позиции
  `ChangeBrowsePosition`, без префикса ветки; `GetItemID` возвращает полный
  display-путь. `ldAskItemID` разрешает исходный ItemID сервера обратно в тег, поэтому
  `AddItems` работает и с display-путём, и с оригинальным ItemID.
- **Обход на сервере.** `TunnelServer` теперь объединяет иерархический и плоский обход
  (flat-pass как страховка от пропусков), ключ посещённых веток — полный ItemID ветки
  (`GetItemID`) вместо склейки коротких имён, добавлена диагностика: листья, ветки,
  ошибки `GetItemID`, дубликаты ItemID/веток, «flat-only» теги.

### Исправлено в службе

- `--install` для уже установленной службы останавливает старый процесс и вызывает
  `ChangeServiceConfigA`, переписывая `ImagePath` на новый `.exe` (раньше падало с
  `ERROR_SERVICE_EXISTS` и оставляло старый путь).
- `--uninstall` останавливает службу и ждёт `SERVICE_STOPPED` перед `DeleteService`.
  Именно работающий старый процесс держал `.exe` и не давал удалить каталог релиза.

### Бинарники

| Файл | SHA256 |
|------|--------|
| `TunnelServer.exe` | `89b19a2204d9c965fda639d05ffee0aa94706bd4a5b75658838c6d751b00b550` |
| `TunnelClient.exe` | `f21e6a6924215589909fad94743d71191231af8b253b6baacbe9320a41c86dec` |
| `TunnelSetup.exe` | `98bb97d51745d9749874fa3cf5f7316e3cc3887fbd09ff41ad3a62be6c580ede` (без изменений) |

`check_w2k_compat.py`: PASSED для всех трёх (PE32/i386, подсистема 5.00, без
XP+/post-W2K импортов; новые `ChangeServiceConfigA`, `ControlService`,
`QueryServiceStatus` входят в W2K-базу `compat/w2k/advapi32.def`).

### Проверено

- `check_w2k_compat.py` — PASSED.
- Синтетический TunnelServer: 7848 имён → `7848 unique, 0 failed`, подписка 7848.
- Собственный OPC-клиент (IOPCBrowseServerAddressSpace + IOPCItemMgt):
  корневые ветки — ровно `Zond`; в ветке листья короткие (`1 іту КТ2`, `… (2)`, `… (3)`);
  `GetItemID(short leaf)` → полный display-путь; `AddItems` с display-путём — `S_OK`;
  `AddItems` с исходным ItemID (включая хвостовой пробел) — `S_OK`;
  неизвестный ItemID — `OPC_E_UNKNOWNITEMID`.
- MatrikonOPC Explorer на этой машине не установлен; проверка выполнена эквивалентным
  OPC DA 2.0 клиентом через `opcproxy.dll`. На стенде нужно повторить раскрытие ветки,
  фильтр и добавление тега.

---

## v1.1.1 — лицензионное оформление, документация, `BranchSep`

Релиз не меняет бинарный протокол и не затрагивает фикс `_crt_atexit` (коммит
`7a22c83`) или PE-подсистему 5.00. Изменения — юридические, документальные и
конфигурационные.

### Что добавлено

- **`LICENSE`** — GNU LGPL v2.1 для LightOPC / компонентной модели.
- **`THIRD_PARTY_NOTICES.md`** — инвентаризация копирайтов: LightOPC (Timofei
  Bondarenko, Kostya Volovich), unilog (те же авторы), заголовки OPC Foundation
  (All Rights Reserved), собственный код проекта.
- **`docs/CHANGELOG.md`**, **`docs/FAQ.md`**, **`docs/announce.md`** — release
  notes, разбор частых ошибок (`0x800401F3`, права службы, брандмауэр, плоский
  браузер, кириллица, `COMM_FAILURE`) и тексты анонса RU/EN.
- **`README.md`** — TL;DR, быстрый старт, таблица SHA256, Known Issues / Roadmap,
  раздел «Лицензия», SEO-термины.

### Что изменено

- **`client.ini`** — параметр `BranchSep` (по умолчанию `/`) для иерархического
  просмотра пространства имён OPC DA. Пустое значение — плоский список.
- **`TunnelClient/main.cpp`** — чтение `BranchSep` в `LoadConfig()` и передача в
  LightOPC через `driver.ldBranchSep` (ранее использовался фиксированный
  разделитель библиотеки). Логирование выбранного разделителя при старте.

### Бинарники

Все три `.exe` собраны из базы `7a22c83` с правкой `BranchSep`, прошли
`scripts/check_w2k_compat.py` (PE32/i386, подсистема 5.00, без XP+/post-W2K
импортов):

| Файл | SHA256 |
|------|--------|
| `TunnelServer.exe` | `bd3682652070280bfcebd5dfe80ffc1769474fb869aed41c3a756ae5892cea91` |
| `TunnelClient.exe` | `b69552a13598026627acad858a36710723e75b3b059800040af366f6bcbf1b70` |
| `TunnelSetup.exe` | `98bb97d51745d9749874fa3cf5f7316e3cc3887fbd09ff41ad3a62be6c580ede` |

Контрольные суммы архивов — в `SHA256SUMS.txt` среди ассетов релиза.

---

## v1.1.0 — стабильная сборка для Windows 2000 SP4 x86

### Что изменено

- **Фикс бесконечного цикла `_crt_atexit`/`atexit` (коммит `7a22c83`).** 
  В MinGW `atexit` был алиасом `_crt_atexit`, что вызывало взаимный `jmp` цикл в PE (вечный перезапуск при выходе). Исправлено: `_crt_atexit`/`rand_s` заменены локальными W2K-совместимыми реализациями в `Common/w2k_compat.cpp` с динамическим разрешением через `GetModuleHandleA("msvcrt.dll")`/`GetProcAddress`. Цикл устранён.

- **PE подсистема ровно 5.00 (Windows 2000).** Все три `.exe` (`TunnelServer.exe`, `TunnelClient.exe`, `TunnelSetup.exe`) собираются с `-Wl,--subsystem,console:5.00` / `windows:5.00`.

- **Обязательная проверка совместимости `scripts/check_w2k_compat.py`.** Проверяет PE32/i386, версию подсистемы 5.00, отсутствие запрещённых XP+/post-W2K импортов (`GetThreadId`, `AddVectoredExceptionHandler`, `EncodePointer`, `RegGetValueA`, `getaddrinfo`, `_fseeki64`, secure CRT `*_s`, `_crt_atexit`, `rand_s` и др.). Шаг обязателен в `Makefile` и `.github/workflows/build-win2k.yml`.

- **Урезанные import-библиотеки W2K.** `scripts/build_w2k_import_libs.py` + `.def` файлы (`compat/w2k/{kernel32,msvcrt,ws2_32,advapi32}.def`) гарантируют, что обращение к отсутствующим на W2K API падает на этапе линковки.

- **W2K шим `GetThreadId`.** `Common/wrap_getthreadid.cpp` заменяет XP+ `GetThreadId` на `NtQueryInformationThread(ThreadBasicInformation)` со слотом `__imp__GetThreadId@4`.

### Проверенный объём

- **7848 тегов** на сервере **Zond2006.OPCServer_1.1** — подписка и чтение значений работают без ошибок. Подтверждено в логах сборки и CI.

### Все три exe пересобраны

| Исполняемый файл | PE | Подсистема | Статус `check_w2k_compat.py` |
|------------------|----|------------|------------------------------|
| `TunnelServer.exe` | PE32, i386 | 5.00 | PASSED |
| `TunnelClient.exe` | PE32, i386 | 5.00 | PASSED |
| `TunnelSetup.exe` | PE32, i386 | 5.00 (GUI) | PASSED |

### CI

- GitHub Actions workflow `.github/workflows/build-win2k.yml` — сборка win32 инструментажем + обязательный `check_w2k_compat.py`.
- CI зелёный на коммите `7a22c83` (ран 51308656892).
- Ассеты GitHub Release v1.1.0 перезагружены после фикса `_crt_atexit`.

### SHA256 (локальная сборка на базе 7a22c83)

| Файл | SHA256 |
|------|--------|
| `TunnelServer.exe` | `bd3682652070280bfcebd5dfe80ffc1769474fb869aed41c3a756ae5892cea91` |
| `TunnelClient.exe` | `b69552a13598026627acad858a36710723e75b3b059800040af366f6bcbf1b70` |
| `TunnelSetup.exe` | `98bb97d51745d9749874fa3cf5f7316e3cc3887fbd09ff41ad3a62be6c580ede` |

> Контрольные суммы `source.zip` и `win32.zip` возьмите со страницы [GitHub Releases v1.1.0](https://github.com/fwtbt-dead/opcda-tunnel/releases/tag/v1.1.0).

### Текущая работа (следующий релиз)

- Сохранение иерархии дерева тегов через `IOPCBrowseServerAddressSpace` (ветви `Зонд → Значение → Репер → …`) вместо плоского списка.
- Явное сопоставление отображаемого пути и серверного ItemID.
- Проверка кириллицы/транслитерации в MatrikonOPC Explorer (развёртывание ветвей, фильтр, добавление тега).

### Ограничения

- Трафик TCP не шифруется — только доверенная сеть (или VPN на уровне ОС).
- Базовые типы `VARIANT`: `VT_I1`, `VT_UI1`, `VT_I2`, `VT_UI2`, `VT_I4`, `VT_UI4`, `VT_R4`, `VT_R8`, `VT_BOOL`, `VT_BSTR`, `VT_DATE`. Массивы и пользовательские типы не передаются.
- Одно TCP-подключение на `TunnelServer.exe` одновременно.
