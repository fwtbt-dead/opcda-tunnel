# OPC DA Tunnel

Двухуровневый туннель OPC DA 2.0 для связи SCADA-клиента с удалённым OPC DA
сервером через обычный TCP — без сложностей с DCOM, NAT и VPN. Сборка
совместима с **Windows 2000 SP4 x86** и **Windows XP SP3 x86** (PE32/i386,
подсистема `5.00`, без импортов XP+/Vista+), компилятор MinGW-w64
i686 win32-thread, C++98.

```
[Remote OPC DA Server] <--COM--> [TunnelServer.exe] <--TCP--> [TunnelClient.exe + LightOPC] <--COM--> [SCADA]
```

**TL;DR:** если ваш OPC DA 2.0 сервер (например,
`Zond2006.OPCServer_1.1`) находится за NAT/брандмауэром или в другой сети, где
DCOM не проходит, этот туннель пробрасывает OPC DA поверх TCP.
`TunnelServer.exe` ставится рядом с OPC-сервером и работает как OPC-клиент;
`TunnelClient.exe` ставится рядом со SCADA и представляет собой локальный
OPC DA сервер на базе **LightOPC**, к которому SCADA подключается через обычный
COM.

- **OPC DA tunnel** — проброс OPC DA 2.0 поверх TCP без DCOM;
- **Windows 2000 SP4 / Windows XP SP3** — целевые ОС (PE32 subsystem 5.00);
- **Zond2006.OPCServer_1.1 + LightOPC** — проверенный профиль: 15 696 тегов,
  ветки `Zond` и `Зонд`, качество `DATA_CHANGE` `0x00C0`;
- **TunnelServer.exe** — COM-клиент OPC DA + TCP-сервер, кэш Browse,
  пакетные `AddItems`/`SetActiveState`, отменяемые операции;
- **TunnelClient.exe** — TCP-клиент + локальный OPC DA сервер (`LightOPC`),
  строит дерево тегов для SCADA;
- **TunnelSetup.exe** — общее GUI настройки сервера и клиента, проверка TCP,
  просмотр тегов и управление службами.

## Релиз 1.1.5

Основные изменения v1.1.5 (подробности и SHA256 — в
[`docs/CHANGELOG.md`](docs/CHANGELOG.md)):

- **Исправлен `0xC0040008` при старте подписки в `TunnelClient`.** Теги
  LightOPC создаются с конкретным `VARTYPE = VT_R8` вместо `VT_EMPTY`: пустой
  тип давал `loTF_EMPTY`, и `AddItems`/`ValidateItems` отклоняли тег до прихода
  первого обновления данных.
- **Нормализация смешанных Latin/Cyrillic `ItemID`.** Потоковые функции
  `NormalizeIncomingUtf8` и `Utf8ToWideStrict` в `TunnelClient` сохраняют
  валидный UTF-8 побайтно, а невалидные байты CP1251 конвертируют без
  double-encoding и lossy-подстановок. Для `Valves.*` в лог пишутся hex-дампы
  `itemId`/`browseName` до и после нормализации.
- **Единая UTF-8-нормализация на сервере.** Конфиги, `ItemID`, `browseName`,
  сегменты путей, `BrowseExcludeBranches` и логи `TunnelServer`/`TunnelClient`
  используют UTF-8 (логи — UTF-8 без BOM, старый лог при старте
  переименовывается в `.old`). Ветвление Zond2006 (`Zond`/`Зонд`, включая
  `Valves.*`) подтверждено в MatrikonOPC Explorer.
- **Немедленная отмена операций при обрыве.** При `10053`/`10054`, смене
  `generation` или остановке службы проверки выполняются до и после каждого
  батча `AddItems`/`SetActiveState`, а также в циклах `Browse` и паузах; первая
  ошибка отправки помечает сессию мёртвой (`g_sessionDead`), старые
  `generation` не блокируют новые подключения и `BROWSE_REQ`/`BROWSE_RESP_TREE`.
- **Остановка службы без `1053`.** `SERVICE_CONTROL_STOP` выставляет
  `g_stopEvent`, закрывает/будит сокеты, отменяет фоновую работу и обновляет
  `SERVICE_STOP_PENDING` (`dwWaitHint`/`dwCheckPoint`). `ServiceStopWatchdog`
  раз в 5 секунд пишет в лог, какой COM-вызов (`AddItems`, `SetActiveState`,
  `Browse`, `RemoveItems`, `Init/Shutdown`) и какой диапазон батча держат
  остановку.

## Состав

| Файл | Назначение |
|------|----------|
| `TunnelServer/TunnelServer.exe` | серверная часть (COM-клиент OPC DA + TCP-сервер) |
| `TunnelServer/server.ini` | конфигурация серверной части |
| `TunnelServer/exclude_items.txt` | список исключаемых ItemID (по одному на строку) |
| `TunnelClient/TunnelClient.exe` | клиентская часть (TCP-клиент + локальный OPC DA сервер) |
| `TunnelClient/client.ini` | конфигурация клиентской части |
| `Common/` | бинарный протокол туннеля |
| `TunnelSetup/` | общий GUI настройки сервера и клиента (`TunnelSetup.exe`) |
| `third_party/` | OPC-заголовки, LightOPC, unilog |
| `scripts/check_w2k_compat.py` | проверка PE32/i386, подсистемы 5.00 и импортов |
| `.github/workflows/build-win2k.yml` | сборка в GitHub Actions |
| `docs/` | CHANGELOG, FAQ, announce |
| `LICENSE` | GNU LGPL v2.1 (LightOPC / компонентная модель) |
| `THIRD_PARTY_NOTICES.md` | сторонние компоненты и лицензионные уведомления |

## Быстрый старт (Zond2006.OPCServer_1.1)

### 1. Серверная сторона (рядом с OPC DA сервером)

Отредактируйте `TunnelServer/server.ini`:

```ini
[Server]
Port=9000
OpcProgId=Zond2006.OPCServer_1.1
UpdateRate=1000
Deadband=0.0
LogLevel=2

BrowseCacheTtlSec=600
BrowseMaxItems=500000
BrowseBranchFilter=
BrowseOnConnect=0

SubscribeMode=all
SubscribeBatchSize=2000
SubscribeBatchDelayMs=20
SubscribeMaxItems=0

; Исключаемые ветки (подстроки ItemID/сегментов пути), через ';' или ','
BrowseExcludeBranches=ADB;АБД;Асинхронные данные;Async data
ExcludeItems=
ExcludeItemPatterns=
ExcludeItemsFile=exclude_items.txt
```

Запустите:

```bat
TunnelServer.exe                 :: консольный режим, остановка Ctrl+C
TunnelServer.exe --install       :: установить службу OpcDaTunnelServer
net start OpcDaTunnelServer      :: запустить службу
TunnelServer.exe --service       :: запуск в режиме службы (вызывает SCM)
TunnelServer.exe --uninstall     :: остановить и удалить службу
```

Убедитесь, что порт `9000` открыт в брандмауэре (TCP входящий), а учётная запись
службы имеет доступ к локальному/удалённому OPC-серверу и DCOM.

### 2. Клиентская сторона (рядом со SCADA)

Отредактируйте `TunnelClient/client.ini`:

```ini
[Client]
ServerIp=127.0.0.1
ServerPort=9000
LocalProgId=OPC.TunnelClient
ReconnectIntervalMs=3000
BranchSep=.
LogLevel=2
```

Зарегистрируйте COM-сервер и запустите:

```bat
TunnelClient.exe --regserver     :: зарегистрировать COM-сервер (LocalServer32)
TunnelClient.exe                 :: консольный режим
TunnelClient.exe --install       :: установить службу OpcDaTunnelClient
net start OpcDaTunnelClient      :: запустить службу
TunnelClient.exe --unregserver   :: снять регистрацию COM
```

### 3. Подключение из SCADA

В SCADA добавьте OPC DA сервер с ProgID из `client.ini` (по умолчанию
`OPC.TunnelClient`). Туннель представит теги удалённого сервера как локальные,
включая дерево ветвей `Zond`/`Зонд`.

### 4. Проверка через `TunnelSetup.exe`

```bat
TunnelSetup.exe :: режим «Клиент» → «Проверить TCP» (connect + MSG_HEARTBEAT)
```

`TunnelSetup.exe` кладётся в один каталог с `TunnelServer.exe` и
`TunnelClient.exe`.

## Установка и обновление служб (`TunnelServer`, `TunnelClient`, `TunnelSetup`)

Имена служб: `OpcDaTunnelServer` (сервер) и `OpcDaTunnelClient` (клиент).
Обе устанавливаются с автозапуском (`SERVICE_AUTO_START`) и запускаются как
`"<путь>\TunnelServer.exe" --service` / `"<путь>\TunnelClient.exe" --service`.
Для клиента дополнительно нужна регистрация COM (`--regserver`), иначе SCADA
получит `0x800401F3`.

### Чистая установка

1. **На машине с OPC-сервером:** скопируйте каталог `opcda-tunnel-1.1.5`,
   настройте `server.ini`, выполните `TunnelServer.exe --install`, затем
   `net start OpcDaTunnelServer` (или кнопка «Установить»/«Запустить» в
   `TunnelSetup.exe` → режим «Сервер»).
2. **На машине со SCADA:** настройте `client.ini`, выполните
   `TunnelClient.exe --install`, `TunnelClient.exe --regserver`, затем
   `net start OpcDaTunnelClient` (или кнопки `TunnelSetup.exe` → режим «Клиент»).
3. **`TunnelSetup.exe`:** положите рядом с `.exe`, используйте для проверки TCP
   («Проверить TCP»), просмотра тегов, сохранения `.ini`, установки/удаления и
   запуска/остановки служб. При первом сохранении исключений `TunnelSetup`
   подставляет `BrowseExcludeBranches=ADB;АБД;Асинхронные данные;Async data` и
   создаёт `exclude_items.txt` с сохранением ручных записей.

### Обновление с предыдущей версии (включая 1.1.4 и старше)

1. В каталоге **старого** релиза остановите и удалите службы, чтобы
   освободить `.exe`:
   ```bat
   TunnelClient.exe --uninstall
   TunnelClient.exe --unregserver
   TunnelServer.exe --uninstall
   ```
   `--uninstall` останавливает службу и ждёт `SERVICE_STOPPED`; при
   необходимости проверьте в Диспетчере задач, что процессы завершены.
2. Скопируйте новый каталог `opcda-tunnel-1.1.5` (не поверх старого).
3. В каталоге **нового** релиза установите и запустите службы:
   ```bat
   TunnelServer.exe --install
   net start OpcDaTunnelServer
   TunnelClient.exe --install
   TunnelClient.exe --regserver
   net start OpcDaTunnelClient
   ```
   `--install` для уже существующей службы останавливает старый процесс и
   переписывает `ImagePath` на текущий `.exe`, но чистое обновление через
   `--uninstall`/`--install` надёжнее.
4. Запустите `TunnelSetup.exe` из нового каталога, проверьте `.ini`, «Проверить
   TCP» и при необходимости «Просмотр тегов».

Старый каталог после остановки служб и снятия регистрации COM можно удалить.
Если файл занят, проверьте `HKCR\CLSID\{8F3C7A10-5B2E-4C9D-9A41-2D7E6B10C351}\LocalServer32`
(в 32-битном представлении — `HKCR\WOW6432Node\CLSID\...`) и запущенные
COM-клиенты SCADA.

## Сборка

Готовая сборка скачивается из GitHub Releases (ассеты `*-win32.zip`,
`*-source.zip`, `*-SHA256SUMS.txt`) или из GitHub Actions (artifact
`opcda-tunnel-win2k`).

Сборка выполняется через `Makefile` кросс-компилятором MinGW-w64 i686 с
**win32-thread** runtime (не posix/winpthreads). На Debian/Ubuntu:

```bash
sudo apt-get install g++-mingw-w64-i686-win32 make python3
sudo update-alternatives --set i686-w64-mingw32-g++ /usr/bin/i686-w64-mingw32-g++-win32
make            # сборка + обязательная проверка импортов
make exes       # только сборка exe
make check      # только проверка PE/импортов
```

Локально на Windows сборка запускается из MSYS2/Git Bash с win32-thread
тулчейном в `PATH`, например:

```bash
mingw32-make PYTHON=python \
  DLLTOOL=/c/tools/mingw32-win32/mingw32/i686-w64-mingw32/bin/dlltool.exe \
  AR=/c/tools/mingw32-win32/mingw32/i686-w64-mingw32/bin/ar.exe \
  WINDRES=/c/tools/mingw32-win32/mingw32/i686-w64-mingw32/bin/windres.exe
```

Если `libmsvcrt.a` тулчейна лежит нестандартно, путь к каталогу с ним передаётся
через `SYS_LIBDIR=...`.

`make` собирает `build/TunnelServer.exe`, `build/TunnelClient.exe` и
`build/TunnelSetup.exe`. Перед линковкой скрипт
`scripts/build_w2k_import_libs.py` создаёт в `build/w2k-lib/` урезанные
import-библиотеки по спискам `compat/w2k/*.def`: `kernel32`, `msvcrt`, `ws2_32`,
`advapi32`. Поэтому обращение к XP+/Vista+ API, отсутствующему в списке, падает
уже на этапе линковки (`undefined reference`).

После сборки **обязательно** выполняется `scripts/check_w2k_compat.py`: он
проверяет PE32/i386, версию подсистемы ровно `5.00`, печатает все импортируемые
функции по каждой DLL и завершается с ошибкой при наличии запрещённых XP+/post-W2K
символов (`AddVectoredExceptionHandler`, `GetThreadId`, `EncodePointer`,
`RegGetValueA`, `getaddrinfo`, `_fseeki64`, secure CRT `*_s` и т.п.). Ожидаемый
итог: `RESULT: OK (PE subsystem 5.00, no XP+/post-W2K imports)`. Тот же шаг
является обязательным в `.github/workflows/build-win2k.yml`.

Важные особенности компиляции:

- `third_party/opc/opcda_i.c` и `opccomn_i.c` собираются **компилятором C**
  (`gcc -x c`), иначе IID-символы не попадают в объектный файл;
- `third_party/unilog` также собирается как C, причём `condsb.c`, `lwsynch.c`,
  `rwlock.c` не компилируются отдельно — они уже включены в `lightopc/losynch.c`;
- LightOPC компилируется как C++ (`g++ -x c++ -std=c++98`), кроме `SAMPLE.cpp` и
  `dllmain.c`;
- `TunnelSetup/TunnelSetup.rc` собирается `windres --codepage=1251`,
  `TunnelSetup/main.cpp` — с `-finput-charset=utf-8 -fexec-charset=cp1251`,
  линковка GUI (`-mwindows`, `-Wl,--subsystem,windows:5.00`, `-lcomctl32 -lole32
  -loleaut32 -luuid -lws2_32 -ladvapi32 -lshell32`). Для `TunnelSetup/main.cpp`
  используются только `-ICommon -Ithird_party/opc`: подключать
  `third_party/lightopc/fake-inc` нельзя, иначе его заглушка `comcat.h`
  перекрывает системный `comcat.h` и скрывает `IOPCServerList`/`IEnumGUID`;
- `GetThreadId` (XP+) заменён на `NtQueryInformationThread(ThreadBasicInformation)`
  в `Common/wrap_getthreadid.cpp`; `_crt_atexit`/`rand_s` из нового CRT заменены
  локальными W2K-совместимыми реализациями в `Common/w2k_compat.cpp`.

## Настройка

### server.ini

```ini
[Server]
Port=9000
OpcProgId=Zond2006.OPCServer_1.1
UpdateRate=1000
Deadband=0.0
LogLevel=2
```

Основные ключи:

- `Port` — TCP-порт, который слушает `TunnelServer.exe`;
- `OpcProgId` — ProgID OPC DA 2.0 сервера (для Zond2006 —
  `Zond2006.OPCServer_1.1`);
- `UpdateRate` — период обновления группы подписки, мс;
- `Deadband` — мёртвая зона группы, %;
- `LogLevel` — `0` ERROR, `1` WARN, `2` INFO, `3` DEBUG;
- `BrowseCacheTtlSec` — TTL кэша результата Browse в секундах (по умолчанию
  600, `0` отключает кэш);
- `BrowseMaxItems` — предохранительный лимит числа тегов в ответе Browse (по
  умолчанию 500000);
- `BrowseBranchFilter` — необязательный фильтр веток (подстроки через `;`/`,`);
- `BrowseOnConnect` — `1` обновлять кэш Browse при подключении клиента, `0` —
  использовать прогретый кэш/кэш прошлого обхода;
- `SubscribeMode` — `all` (по умолчанию), `filtered` (только ветки из
  `BrowseBranchFilter`) или `demand` (не активировать теги без фильтра/лимита);
- `SubscribeBatchSize` — размер батча `AddItems`/`SetActiveState` (по умолчанию
  2000); `SubscribeBatchDelayMs` — пауза между батчами, мс;
- `SubscribeMaxItems` — максимум тегов в одной подписке (`0` — без лимита);
- `BrowseExcludeBranches` — исключаемые ветки: подстроки (без учёта регистра
  ASCII) через `;` или `,`, проверяются по полному `ItemID` и каждому сегменту
  пути; те же исключения применяются в Browse и Subscribe (включая
  `SubscribeMode=all`). Для Zond2006 `TunnelSetup` по умолчанию предлагает
  `ADB;АБД;Асинхронные данные;Async data`;
- `ExcludeItems` — точные ItemID через `;` (без учёта регистра);
- `ExcludeItemPatterns` — шаблоны с `*` и `?` через `;` (без `*`/`?` работают
  как подстрока);
- `ExcludeItemsFile` — файл со списком исключений (по умолчанию
  `exclude_items.txt`, строки с `;`/`#` — комментарии, относительный путь от
  каталога `.exe`).

Строки в `.ini` могут быть в UTF-8 или CP1251 — сервер нормализует их в UTF-8.
Исключения из `BrowseExcludeBranches`/`ExcludeItems*` кэшируются по последнему
Browse и применяются при подписке; количество исключённых веток/элементов
пишется в лог (`Excluded ... cache rebuilt`, `Subscribe filtering: ...`).

### client.ini

```ini
[Client]
ServerIp=127.0.0.1
ServerPort=9000
LocalProgId=OPC.TunnelClient
ReconnectIntervalMs=3000
BranchSep=.
LogLevel=2
```

- `ServerIp`/`ServerPort` — адрес `TunnelServer.exe`;
- `LocalProgId` — ProgID, под которым регистрируется локальный OPC DA сервер;
- `ReconnectIntervalMs` — начальная пауза между попытками переподключения
  (далее backoff до 30 с; минимум 100 мс);
- `BranchSep` — разделитель ветвей иерархии тегов. В поставляемом `client.ini`
  задано `.` для Zond2006 (`Зонд.Значение.Репер...`); для других серверов
  укажите их разделитель ItemID (например, `/`). Если параметр отсутствует,
  используется `/`. Пустое значение — плоский список. Символ `/` внутри имени
  ветки (например, `Два бита / Краны`) при `BranchSep=.` является обычным
  символом имени, а не разделителем;
- `LogLevel` — как на сервере.

Пути к `.ini` и лог-файлам определяются относительно каталога `.exe` (через
`GetModuleFileNameA`).

## Иерархия тегов (`Available Tags`) и Zond2006

`TunnelClient.exe` строит дерево из полных ItemID удалённого сервера:

- **displayName** (сегмент ветки/листа) — то, что видит SCADA в `Available Tags`
  и в дереве;
- **fullItemId** — исходный ItemID сервера, который уходит в `AddItems`, подписку
  и сообщения `MSG_SUBSCRIBE_REQ` / `MSG_WRITE_REQ`.

Профиль стенда **Zond2006.OPCServer_1.1**: **15 696 тегов** — по **7 848** под
корнями `Zond` и `Зонд`, `DATA_CHANGE` с качеством `0x00C0`
(`OPC_QUALITY_GOOD`). Ветки, содержащие `Valves.*`, корректно читаются и
отображаются после нормализации UTF-8 (подтверждено в MatrikonOPC Explorer).

Начиная с v1.1.4 сервер передаёт `itemId` и `browseName` раздельно
структурированным ответом `MSG_BROWSE_RESP_ITEMS`, а для новых клиентов —
`MSG_BROWSE_RESP_TREE` с явными сегментами пути веток от удалённого browse
(с сохранением старого `MSG_BROWSE_RESP` для совместимости). Клиент строит
дерево LightOPC из этих сегментов, поэтому оба корня `Zond`/`Зонд`,
промежуточные ветки сортировки и имена с `/` (например, `Два бита / Краны`) не
зависят от разбиения `itemId` по `BranchSep`. Для старых серверов и flat-only
тегов остаётся fallback: `MSG_BROWSE_RESP_ITEMS` и разбиение `itemId` по
`BranchSep`. Корневые алиасы `Zond`/`Зонд` обходятся независимо даже при
одинаковом canonical ID ветки; в логе сервера для них есть
`Root branch[...]`, в логе клиента — `Tag tree root['...']: N tags`.
Канонический `itemId` никогда не обрезается, не сворачивает пробелы
(`1ДЭ01     КП0`) и не подменяется коротким именем листа, если `GetItemID()`
не вернул полный путь.

В v1.1.5 добавлена потоковая нормализация смешанных Latin/Cyrillic `ItemID`:
`NormalizeIncomingUtf8` сохраняет валидные UTF-8 последовательности и
конвертирует невалидные байты CP1251 в UTF-8 по одному, а `Utf8ToWideStrict`
выполняет строгое UTF-8 → UTF-16 без посимвольной подстановки. Для первого
тега с `Valves.` в лог клиента пишутся `Valves tag BEFORE normalize` и
`Valves tag AFTER normalize` с hex-дампами `itemId`/`browseName` и сегментов
пути.

Сегменты нормализуются для отображения: обрезаются ведущие/хвостовые пробелы,
NBSP и управляющие символы, внутренние пробельные последовательности
сворачиваются в один пробел. Ключ ветки сравнивается без учёта регистра
(ASCII + кириллица + греческий), поэтому «М»/«м», `"РЕСТАРТЫ М"` и
`"РЕСТАРТЫ  М"` больше не дают двух одинаковых узлов. Если два разных полных
ItemID дают одинаковое короткое имя, второй получает суффикс ` (2)`, ` (3)`;
ни один тег не отбрасывается.

`IOPCBrowseServerAddressSpace` (LightOPC) отдаёт элементы относительно текущей
позиции `ChangeBrowsePosition`: в ветке `Zond/Value/Reper/For system numbers`
листья видны как `1 іту КТ2`, без склеенного префикса. `GetItemID` возвращает
полный display-путь, а `AddItems` принимает как его, так и исходный ItemID
сервера (обратное разрешение через `ldAskItemID`).

Исключения (`BrowseExcludeBranches`, `ExcludeItems`, `ExcludeItemPatterns`,
`ExcludeItemsFile`) применяются и к Browse, и к Subscribe; при этом handles
клиента сохраняют исходные 1-based позиции из `SUBSCRIBE_REQ`, чтобы
`DATA_CHANGE` не сдвигался после фильтрации.

Диагностика в `TunnelClient.log`:

```
Browse response: 7848 names, 7848 unique ItemIDs, 0 duplicates, 0 empty
Tag tree: registered 7848 new, 0 reused, 16 disambiguated, 0 failed, 0 skipped
Tag tree paths: explicit from remote browse=7848, inferred from ItemID=0 (BranchSep=yes)
Sent subscribe request for 7848 tags
```

При ошибках `AddItems` сервер пишет сводку по кодам HRESULT и первые 20
примеров с `itemId`, hex-байтами и представлением в ACP (для диагностики
кодировки). Пример:

```
AddItems failed for 2 of 16037 tag(s); HRESULT summary: 0xC0040007 x2
AddItems failure[123]: hr=0xC0040007 itemId='...' hex='...' acp='...'
```

## Графическая настройка (`TunnelSetup.exe`)

`TunnelSetup.exe` — общее окно настройки с переключателем режима
**«Сервер» / «Клиент»**. Требования: Windows 2000 SP4+ / Windows XP SP3 x86,
для поиска OPC-серверов — OPC Core Components (OPCEnum); при его отсутствии
список строится по реестру (`HKCR`).

### Режим «Сервер»

- поля `Port`, `OpcProgId`, `UpdateRate`, `Deadband`, `LogLevel`; кнопка
  «Найти OPC…» перечисляет OPC DA 2.0 серверы (`CATID_OPCDAServer20`), щелчок
  по списку подставляет ProgID;
- «Проверить подключение»: `CLSIDFromProgID` → `CoCreateInstance(IOPCServer)` →
  `GetStatus` (выводится Vendor и состояние сервера);
- «Сохранить server.ini» — запись в `server.ini` рядом с `TunnelSetup.exe`;
- настройка исключений: подставляет `BrowseExcludeBranches` по умолчанию,
  разбирает `TunnelServer.log` на ошибки `AddItems` и дополняет
  `exclude_items.txt`, сохраняя ручные записи;
- кнопки службы: «Установить» (`CreateService`, автозапуск,
  `"TunnelServer.exe" --service`), «Удалить», «Запустить», «Остановить».

### Режим «Клиент»

- поля `ServerIp`, `ServerPort`, `LocalProgId`, `ReconnectIntervalMs`,
  `BranchSep`, `LogLevel`;
- «Проверить TCP»: неблокирующий `connect` с таймаутом и отправка
  `MSG_HEARTBEAT`;
- «Просмотр тегов»: `MSG_BROWSE_REQ` → `MSG_BROWSE_RESP` (список тегов
  сервера); ожидание ответа до 45 с, повторный просмотр в течение TTL кэша
  `TunnelServer` обслуживается кэшем;
- «Сохранить client.ini» — запись в `client.ini` рядом с `TunnelSetup.exe`;
- кнопки службы (`TunnelClient.exe --service`, автозапуск) и регистрации COM
  («Зарегистрировать --regserver» / «Снять --unregserver» через
  `TunnelClient.exe`).

Длительные операции (поиск OPC, проверка подключения, просмотр тегов)
выполняются в фоновых потоках, окно не блокируется. Файлы
`TunnelServer.exe`/`TunnelClient.exe` должны находиться в одном каталоге с
`TunnelSetup.exe`.

## Запуск

### Серверная сторона

```bat
TunnelServer.exe                 :: консольный режим, остановка Ctrl+C
TunnelServer.exe --install       :: установить службу
TunnelServer.exe --uninstall     :: удалить службу
TunnelServer.exe --service       :: запуск в режиме службы (вызывает SCM)
```

### Клиентская сторона

```bat
TunnelClient.exe --regserver     :: зарегистрировать COM-сервер (LocalServer32)
TunnelClient.exe                 :: консольный режим
TunnelClient.exe --install       :: установить службу
TunnelClient.exe --uninstall     :: удалить службу
TunnelClient.exe --unregserver   :: удалить регистрацию COM
```

После регистрации в SCADA нужно добавить OPC DA сервер с ProgID из
`client.ini` (по умолчанию `OPC.TunnelClient`).

## Обрыв связи, отмена операций и остановка службы

### Обрыв связи и смена `generation`

`TunnelServer.exe` обслуживает одно TCP-подключение одновременно; при
подключении нового клиента предыдущее закрывается, а его `generation`
становится устаревшим. Отмена операции выполняется по единому условию
(`IsSessionCancelled`/`IsBrowseCancelled`):

- запрос остановки службы (`g_stop`, `g_stopEvent`);
- ошибка/обрыв сокета (`10053 WSAECONNABORTED`, `10054 WSAECONNRESET`, закрытие
  peer, ошибка `select`/`recv`/`send`);
- смена `generation` подключения;
- флаг `g_sessionDead`.

Проверки выполняются **до и после каждого батча** `AddItems` и
`SetActiveState`, внутри `CancelSleep` (паузы и backoff), в циклах `Browse`
(`ListBranches`, `BrowseHierarchy`) и в `OnDataChange`. Первая ошибка отправки
помечает сессию мёртвой и больше не повторяет отправку для этого поколения
(логи троттлятся). Устаревшее поколение не блокирует новое подключение и
обслуживание `BROWSE_REQ`/`BROWSE_RESP_TREE`: новый accept сбрасывает
`g_sessionDead`, выдаёт новый `connection generation`, а `Browse` проверяет
свой `g_browseGeneration`.

Что смотреть в `TunnelServer.log` при эмуляции обрыва во время
`SetActiveState`:

- `recv frame failed on client socket: error=...; session marked dead` или
  `send frame type=... failed: socket error=10053/10054 ...; marking session dead`;
- `Subscribe cancelled before/after SetActiveState batch [a..b): generation=...
  sessionDead=1 stop=0`;
- `Subscribe aborted during SetActiveState: generation=... added=... of ...`;
- далее не должно быть новых `Calling IOPCItemMgt::SetActiveState batch ...` для
  старого поколения;
- `OnDataChange dropped: session dead/stopping` / `Drop data change: session
  dead` вместо повторных отправок;
- новое подключение обслуживается с новым `connection=<N+1>`, `BROWSE_REQ`
  получает ответ, даже если старое поколение было прервано на середине.

### Остановка службы (`net stop`)

При `SERVICE_CONTROL_STOP`/`SHUTDOWN` обработчик службы:

1. выставляет `g_stop` и `g_stopEvent`;
2. помечает сессию мёртвой (`g_sessionDead=1`) и прерывает незавершённые
   операции;
3. вызывает `shutdown(SD_BOTH)` для активного и слушающего сокетов, чтобы
   разбудить заблокированные `recv`/`send`/`select`;
4. сообщает `SERVICE_STOP_PENDING` с `dwWaitHint` и растущим `dwCheckPoint`.

Поток `ServiceStopWatchdog` каждые 500 мс обновляет статус
`SERVICE_STOP_PENDING`, а раз в 5 секунд при активном COM-вызове пишет:

```
Shutdown waiting: thread=main COM op=SetActiveState batch=[2000..4000) busy=5123 ms (stop=1 sessionDead=1)
```

Возможные значения `COM op`: `AddItems`, `SetActiveState`, `Browse`,
`RemoveItems`, `Init/Shutdown`. При остановке во время подписки
`engine.Subscribe` прерывается между батчами, `RemoveItems` пропускается
(`Shutdown requested: skipping RemoveItems ...`), после чего пишутся
`TunnelClient cleanup complete` и `TunnelServer stopped`. Служба переходит в
`SERVICE_STOPPED` без `1053` (если сам OPC-сервер не завис навсегда в
синхронном COM-вызове — тогда watchdog покажет, какой именно вызов и батч
держит остановку).

## Запись значений

Запись из SCADA перехватывается LightOPC (write callback), передаётся на сервер
сообщением `MSG_WRITE_REQ` и выполняется через `IOPCSyncIO::Write`. Результат
возвращается в SCADA сообщением `MSG_WRITE_RESP`.

## Ограничения и известные хвосты

- Трафик TCP не шифруется и не аутентифицируется — туннель рассчитан на
  доверенную сеть. При необходимости используйте VPN/туннель на уровне ОС.
- Поддерживаются базовые типы `VARIANT`: `VT_I1`, `VT_UI1`, `VT_I2`, `VT_UI2`,
  `VT_I4`, `VT_UI4`, `VT_R4`, `VT_R8`, `VT_BOOL`, `VT_BSTR`, `VT_DATE` (и
  `VT_EMPTY`). Массивы и пользовательские типы `VARIANT` не передаются.
- **Расхождение `generation` в логах.** В строках `Subscribe request`/ACK
  используется `subscription generation`, а в строках `AddItems`/
  `SetActiveState` — `connection generation`. Это разные счётчики; их
  несовпадение в логе ожидаемо и не является ошибкой.
- **Отображение UTF-8 в просмотрщиках логов.** Логи пишутся в UTF-8 без BOM;
  старые просмотрщики (например, `notepad` Windows XP или консоль с кодовой
  страницей 866/1251) могут показать кириллицу как «кракозябры». Открывайте
  лог в редакторе с поддержкой UTF-8 (Notepad++/VS Code) или перекодируйте
  отображение. Старый лог при старте переименовывается в `TunnelServer.log.old`/
  `TunnelClient.log.old`, поэтому CP1251 и UTF-8 строки не смешиваются.
- **Разделитель ветвей.** Для fallback-режима (старый сервер или flat-only
  теги) `BranchSep` должен совпадать с разделителем ItemID удалённого
  сервера; в поставляемом `client.ini` задано `.` для Zond2006. Для серверов с
  `/` укажите `BranchSep=/`.
- Кириллица в `ItemID` передаётся в UTF-8; отображение имён зависит от
  OPC-клиента (MatrikonOPC Explorer, SCADA) — часть клиентов не показывает
  Unicode-имена.
- **Одно TCP-подключение.** `TunnelServer.exe` обслуживает одного клиента
  одновременно.
- **Старые теги после смены набора на сервере.** LightOPC не имеет API
  удаления тега, поэтому теги, исчезнувшие на удалённом сервере, остаются в
  пространстве имён до перезапуска `TunnelClient.exe` (значение
  `COMM_FAILURE`). Перезапуск очищает дерево.
- **Синхронный COM-вызов OPC-сервера невозможно прервать извне.** Отмена
  срабатывает между батчами; если сам `Zond2006.OPCServer_1.1` завис внутри
  одного `AddItems`/`SetActiveState`/`Browse`, `ServiceStopWatchdog` фиксирует
  описание и время ожидания, но завершение зависит от таймаута DCOM/OPC.

### Дорожная карта

- Удаление устаревших тегов при переподключении (нужен API `loRemoveRealTag` в
  LightOPC).
- Поддержка `IOPCBrowse` (OPC DA 3.0) на стороне клиента, если потребуется
  клиентам.
- Минимизация аллокаций при повторных открытиях окна выбора тегов.

## Диагностика

Лог-файлы создаются рядом с `.exe`: `TunnelServer.log`, `TunnelClient.log`,
`TunnelSetup.log`. Уровень подробности задаётся `LogLevel` в соответствующем
`.ini`. Файл лога открывается по абсолютному пути от каталога `.exe` с
`FILE_SHARE_READ | FILE_SHARE_WRITE` до чтения `.ini`, LightOPC и регистрации
COM (а `TunnelSetup.log` — до `WSAStartup`/`CoInitializeEx` и диалога), записи
сбрасываются на диск (`FlushFileBuffers`/`LogFlush`) на старте, подключении,
подписке, обрыве, таймауте и закрытии сокета — лог можно читать, не
останавливая службу.

В `INFO` видны `Log opened: ... (share=read, utf-8)`, `Recv/Send frame
type=... payload=... bytes`, `Subscribe request/completed`, `Subscribe ACK from
server`, `Browse response decoded`, `Browse cache hit/updated`, `Data change:
... mapped/missed/good/bad`, `Exclude ...`, `Subscribe cancelled/aborted`,
`Shutdown waiting`, а в `DEBUG` — heartbeat, детали по тегам и `Valves`
hex-дампы.

## Версии и контрольные суммы (v1.1.5)

Таблица SHA256 бинарников релиза v1.1.5 (PE32/i386, подсистема `5.00`,
`check_w2k_compat.py` — `RESULT: OK`):

| Файл | SHA256 | Примечание |
|------|--------|------------|
| `TunnelServer.exe` | `88fdf282e568d93bb8b3f5bc78b38786c5f263355a6e9bfd79013607d394e571` | PE32/i386, подсистема 5.00, W2K/XP-совместимый |
| `TunnelClient.exe` | `c0e150c539e6cd389510bbd857fff1870420943c0025a0feb11e0aefc5488afe` | PE32/i386, подсистема 5.00, W2K/XP-совместимый |
| `TunnelSetup.exe` | `45864336b14080470c2259f9a72fb6a1e2554c86335ce95eaae847866c24c3c2` | PE32/i386, GUI, подсистема 5.00 |

Контрольные суммы архивов `opcda-tunnel-1.1.5-win32.zip` и
`opcda-tunnel-1.1.5-source.zip` перечислены в файле `SHA256SUMS.txt`, который
приложен к каждому [GitHub Release](https://github.com/fwtbt-dead/opcda-tunnel/releases).
В v1.1.5 пересобраны все три `.exe`.

## Лицензия

Компонент **LightOPC** (`third_party/lightopc/`) и библиотека **unilog**
(`third_party/unilog/`) разработаны Тимофеем Бондаренко и Костей Воловичем
(проект Lab43) и предоставляются под **GNU LGPL v2.1** (см. файл `LICENSE`).
При распространении бинарников со статической линковкой LightOPC необходимо
предоставлять исходный код LightOPC (включая модификации) и копию лицензии
LGPL.

Заголовки OPC Foundation (`third_party/opc/`, `opcerror.h` и др.) — copyright
The OPC Foundation (1997–2003), все права защищены. Используются в рамках
License Grant спецификации OPC; распространение бинарников, содержащих
скомпилированные символы из этих заголовков, требует отдельного согласия OPC
Foundation.

Собственный код проекта (`TunnelClient/`, `TunnelServer/`, `TunnelSetup/`,
`Common/`, `scripts/`) не имеет заявленной лицензии в исходниках. Перед
публичным релизом необходимо зафиксировать лицензию проекта и проставить
копирайтные заголовки. Подробности — в `THIRD_PARTY_NOTICES.md`.
