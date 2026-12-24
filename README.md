# OPC DA Tunnel

Двухуровневый туннель OPC DA для связи SCADA-клиента с удалённым OPC DA 2.0 сервером через обычный TCP — без боли с DCOM, NAT и VPN. Сборка совместима с **Windows 2000 SP4 x86 и новее**.

```
[Remote OPC DA Server] <--COM--> [TunnelServer.exe] <--TCP--> [TunnelClient.exe + LightOPC] <--COM--> [SCADA]
```

**TL;DR:** если ваш OPC DA 2.0 сервер находится за NAT/брандмауэrem или в另ой сети, где DCOM не проходит, этот туннель пробрасывает OPC DA поверх TCP. `TunnelServer.exe` ставится рядом с OPC-сервером иacts как OPC-клиент; `TunnelClient.exe` ставится рядом с SCADA и представлет собой локальный OPC DA сервер (на базе LightOPC), к которому SCADA подключается через обычный COM. Поддерживаются Windows 2000 SP4, x86, MinGW-w64 win32-thread, C++98.

- **OPC DA tunnel** — проброс OPC DA 2.0 поверх TCP без DCOM;
- **Windows 2000 SP4** — целевая ОС (PE подсистема 5.00, нет импортов XP/Vista+);
- **DCOM workaround** — альтернатива DCOM для легаси SCADA/АСУ ТП;
- **MinGW-w64** — кросс-компиляция под i686 win32-thread;
- **SCADA** — клиентская сторона выглядит как локальный OPC DA сервер.

- `TunnelServer.exe` запускается рядом с OPC DA сервером, подключается к нему как OPC-клиент (по ProgID), забирает список тегов и данные подписки и передаёт их по TCP.
- `TunnelClient.exe` запускается рядом со SCADA, поднимает локальный OPC DA сервер (`LightOPC`) и отдаёт данные SCADA через обычный COM. Для SCADA это выглядит как локальный OPC DA сервер с ProgID из `client.ini`.

## Состав

| Файл | Назначение |
|------|----------|
| `TunnelServer/TunnelServer.exe` | серверная часть (COM-клиент OPC DA + TCP-сервер) |
| `TunnelServer/server.ini` | конфигурация серверной части |
| `TunnelClient/TunnelClient.exe` | клиентская часть (TCP-клиент + локальный OPC DA сервер) |
| `TunnelClient/client.ini` | конфигурация клиентской части |
| `Common/` | бинарный протокол туннеля |
| `TunnelSetup/` | общий GUI настройки сервера и клиента (`TunnelSetup.exe`) |
| `third_party/` | OPC-заголовки, LightOPC, unilog |
| `.github/workflows/build-win2k.yml` | сборка в GitHub Actions |
| `LICENSE` | GNU LGPL v2.1 (LightOPC / компонентная модель) |
| `THIRD_PARTY_NOTICES.md` | сторонние компоненты и лицензионные уведомления |

## Быстрый старт

### 1. Серверная сторона (рядом с OPC DA сервером)

Отредактируйте `TunnelServer/server.ini`:

```ini
[Server]
Port=9000
OpcProgId=OPC.SomeServer.1
UpdateRate=1000
Deadband=0.0
LogLevel=2
```

Запустите:

```bat
TunnelServer.exe                 :: консольный режим, остановка Ctrl+C
TunnelServer.exe --install       :: установить службу
TunnelServer.exe --service       :: запуск в режиме службы
```

Убедитесь, что порт `9000` открыт в брандмауэре (TCP входящий).

### 2. Клиентская сторона (рядом со SCADA)

Отредактируйте `TunnelClient/client.ini`:

```ini
[Client]
ServerIp=127.0.0.1
ServerPort=9000
LocalProgId=OPC.TunnelClient
ReconnectIntervalMs=3000
LogLevel=2
BranchSep=.
```

Зарегистрируйте COM-сервер и запустите:

```bat
TunnelClient.exe --regserver     :: зарегистрировать COM-сервер (LocalServer32)
TunnelClient.exe                 :: консольный режим
TunnelClient.exe --install       :: установить службу
```

### 3. Подключение из SCADA

В SCADA добавьте OPC DA сервер с ProgID из `client.ini` (по умолчанию `OPC.TunnelClient`). Туннель представит теги удалённого сервера как локальные.

### 4. Проверка порта

```bat
TunnelSetup.exe :: режим «Клиент» → «Проверить TCP» (неблокирующий connect + MSG_HEARTBEAT)
```

## Сборка

Готовая сборка скачивается из GitHub Actions (artifact `opcda-tunnel-win2k`).

Сборка выполняется через `Makefile` кросс-компилятором MinGW-w64 i686 с **win32-thread** runtime (не posix/winpthreads). На Debian/Ubuntu:

```bash
sudo apt-get install g++-mingw-w64-i686-win32 make python3
sudo update-alternatives --set i686-w64-mingw32-g++ /usr/bin/i686-w64-mingw32-g++-win32
make            # сборка + обязательная проверка импортов
make exes       # только сборка exe
make check      # только проверка PE/импортов
```

Локально на Windows сборка запускается из MSYS2/Git Bash с win32-thread тулчейном в `PATH`, например:

```bash
mingw32-make PYTHON=python \
  DLLTOOL=/c/tools/mingw32-win32/mingw32/i686-w64-mingw32/bin/dlltool.exe \
  AR=/c/tools/mingw32-win32/mingw32/i686-w64-mingw32/bin/ar.exe \
  WINDRES=/c/tools/mingw32-win32/mingw32/i686-w64-mingw32/bin/windres.exe
```

Если `libmsvcrt.a` тулчейна лежит нестандартно, путь к каталогу с ним передаётся через `SYS_LIBDIR=...`.

`make` собирает `build/TunnelServer.exe`, `build/TunnelClient.exe` и `build/TunnelSetup.exe`. Перед линковкой скрипт `scripts/build_w2k_import_libs.py` создаёт в `build/w2k-lib/` урезанные import-библиотеки по спискам `compat/w2k/*.def`: `kernel32`, `msvcrt`, `ws2_32`, `advapi32`. Поэтому обращение к XP+/Vista+ API, отсутствующему в списке, падает уже на этапе линковки (`undefined reference`).

После сборки **обязательно** выполняется `scripts/check_w2k_compat.py`: он проверяет PE32/i386, версию подсистемы ровно `5.00`, печатает все импортируемые функции по каждой DLL и завершается с ошибкой при наличии запрещённых XP+/post-W2K символов (`AddVectoredExceptionHandler`, `GetThreadId`, `EncodePointer`, `RegGetValueA`, `getaddrinfo`, `_fseeki64`, secure CRT `*_s` и т.п.). Тот же шаг является обязательным в `.github/workflows/build-win2k.yml`.

Важные особенности компиляции:

- `third_party/opc/opcda_i.c` и `opccomn_i.c` собираются **компилятором C** (`gcc -x c`), иначе IID-символы не попадают в объектный файл;
- `third_party/unilog` также собирается как C, причём `condsb.c`, `lwsynch.c`, `rwlock.c` не компилируются отдельно — они уже включены в `lightopc/losynch.c`;
- LightOPC компилируется как C++ (`g++ -x c++ -std=c++98`), кроме `SAMPLE.cpp` и `dllmain.c`;
- `TunnelSetup/TunnelSetup.rc` собирается `windres --codepage=1251`, `TunnelSetup/main.cpp` — с `-finput-charset=utf-8 -fexec-charset=cp1251`, линковка GUI (`-mwindows`, `-Wl,--subsystem,windows:5.00`, `-lcomctl32 -lole32 -loleaut32 -luuid -lws2_32 -ladvapi32 -lshell32`). Для `TunnelSetup/main.cpp` используются только `-ICommon -Ithird_party/opc`: подключать `third_party/lightopc/fake-inc` нельзя, иначе его заглушка `comcat.h` перекрывает системный `comcat.h` и скрывает `IOPCServerList`/`IEnumGUID`;
- `GetThreadId` (XP+) заменён на `NtQueryInformationThread(ThreadBasicInformation)` в `Common/wrap_getthreadid.cpp`; `_crt_atexit`/`rand_s` из нового CRT заменены локальными W2K-совместимыми реализациями в `Common/w2k_compat.cpp`.

## Настройка

### server.ini

```ini
[Server]
Port=9000
OpcProgId=OPC.SomeServer.1
UpdateRate=1000
Deadband=0.0
LogLevel=2
```

- `Port` — TCP-порт, который слушает `TunnelServer.exe`;
- `OpcProgId` — ProgID локального OPC DA 2.0 сервера;
- `UpdateRate` — период обновления группы подписки, мс;
- `Deadband` — мёртвая зона группы, %;
- `LogLevel` — `0` ERROR, `1` WARN, `2` INFO, `3` DEBUG.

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
- `ReconnectIntervalMs` — пауза между попытками переподключения;
- `BranchSep` — разделитель ветвей иерархии тегов. В поставляемом `client.ini` задано `.` для Zond2006 (`Зонд.Значение.Репер...`); для других серверов укажите их разделитель ItemID (например, `/`). Если параметр отсутствует, используется `/`. Пустое значение — плоский список. Символ `/` внутри имени ветки (например, `Два бита / Краны`) при `BranchSep=.` является обычным символом имени, а не разделителем;
- `LogLevel` — как на сервере.

Пути к `.ini` и лог-файлам определяются относительно каталога `.exe` (через `GetModuleFileNameA`).

## Иерархия тегов (`Available Tags`)

`TunnelClient.exe` строит дерево из полных ItemID удалённого сервера:

- **displayName** (сегмент ветки/листа) — то, что видит SCADA в `Available Tags` и в дереве;
- **fullItemId** — исходный ItemID сервера, который уходит в `AddItems`, подписку и сообщения `MSG_SUBSCRIBE_REQ` / `MSG_WRITE_REQ`.

На стенде Zond2006 v1.1.4 профиль составляет **15 696 тегов**: по **7 848**
под корнями `Zond` и `Зонд`, `DATA_CHANGE` с качеством `0x00C0`.

С v1.1.4 сервер передаёт `itemId` и `browseName` раздельно структурированным
ответом `MSG_BROWSE_RESP_ITEMS`, а для новых клиентов — `MSG_BROWSE_RESP_TREE`
с явными сегментами пути веток от удалённого browse (с сохранением старого
`MSG_BROWSE_RESP` для совместимости). Клиент строит дерево LightOPC из этих
сегментов, поэтому оба корня `Zond`/`Зонд`, промежуточные ветки сортировки и
имена с `/` (например, `Два бита / Краны`) не зависят от разбиения `itemId` по
`BranchSep`. Для старых серверов и flat-only тегов остаётся fallback:
`MSG_BROWSE_RESP_ITEMS` и разбиение `itemId` по `BranchSep`. Корневые алиасы
`Zond`/`Зонд` обходятся независимо даже при одинаковом canonical ID ветки;
в логе сервера для них есть `Root branch[...]`, в логе клиента —
`Tag tree root['...']: N tags`. Канонический `itemId` никогда не обрезается,
не сворачивает пробелы (`1ДЭ01     КП0`) и не подменяется коротким именем
листа, если `GetItemID()` не вернул полный путь.
Именно короткие имена из плоского обхода Zond2006 раньше попадали в `AddItems`
и давали `0xC0040007` (`OPC_E_INVALIDITEMID`). Повторяющиеся представления
сортировки с одинаковыми полными ItemID схлопываются по каноническому
`itemId`, а счётчики имён, веток и дубликатов ItemID ведутся раздельно.

Сегменты нормализуются для отображения: обрезаются ведущие/хвостовые пробелы, NBSP и
управляющие символы, внутренние пробельные последовательности сворачиваются в один
пробел. Ключ ветки сравнивается без учёта регистра (ASCII + кириллица + греческий),
поэтому «М»/«м», `"РЕСТАРТЫ М"` и `"РЕСТАРТЫ  М"` больше не дают двух одинаковых
узлов. Если два разных полных ItemID дают одинаковое короткое имя, второй получает
суффикс ` (2)`, ` (3)`; ни один тег не отбрасывается.

`IOPCBrowseServerAddressSpace` (LightOPC) отдаёт элементы относительно текущей
позиции `ChangeBrowsePosition`: в ветке `Zond/Value/Reper/For system numbers`
листья видны как `1 іту КТ2`, без склеенного префикса. `GetItemID` возвращает полный
display-путь, а `AddItems` принимает как его, так и исходный ItemID сервера
(обратное разрешение через `ldAskItemID`).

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

`TunnelSetup.exe` — общее окно настройки с переключателем режима **«Сервер» / «Клиент»**. Требования: Windows 2000 SP4+ x86, для поиска OPC-серверов — OPC Core Components (OPCEnum); при его отсутствии список строится по реестру (`HKCR`).

### Режим «Сервер»

- поля `Port`, `OpcProgId`, `UpdateRate`, `Deadband`, `LogLevel`; кнопка «Найти OPC…» перечисляет OPC DA 2.0 серверы (`CATID_OPCDAServer20`), щелчок по списку подставляет ProgID;
- «Проверить подключение»: `CLSIDFromProgID` → `CoCreateInstance(IOPCServer)` → `GetStatus` (выводится Vendor и состояние сервера);
- «Сохранить server.ini» — запись в `server.ini` рядом с `TunnelSetup.exe`;
- кнопки службы: «Установить» (`CreateService`, автозапуск, `"TunnelServer.exe" --service`), «Удалить», «Запустить», «Остановить».

### Режим «Клиент»

- поля `ServerIp`, `ServerPort`, `LocalProgId`, `ReconnectIntervalMs`, `LogLevel`;
- «Проверить TCP»: неблокирующий `connect` с таймаутом и отправка `MSG_HEARTBEAT`;
- «Просмотр тегов»: `MSG_BROWSE_REQ` → `MSG_BROWSE_RESP` (список тегов сервера); ожидание ответа до 45 с, повторный просмотр в течение 30 с обслуживается кэшем `TunnelServer`;
- «Сохранить client.ini» — запись в `client.ini` рядом с `TunnelSetup.exe`;
- кнопки службы (`TunnelClient.exe --service`, автозапуск) и регистрации COM («Зарегистрировать --regserver» / «Снять --unregserver» через `TunnelClient.exe`).

Длительные операции (поиск OPC, проверка подключения, просмотр тегов) выполняются в фоновых потоках, окно не блокируется. Файлы `TunnelServer.exe`/`TunnelClient.exe` должны находиться в одном каталоге с `TunnelSetup.exe`.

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

После регистрации в SCADA нужно добавить OPC DA сервер с ProgID из `client.ini` (по умолчанию `OPC.TunnelClient`).

`--install` для уже установленной службы не падает с `ERROR_SERVICE_EXISTS`, а останавливает
старый процесс и переписывает `ImagePath` на текущий `.exe`. `--uninstall` сначала
останавливает службу и ждёт `SERVICE_STOPPED`, затем удаляет её — это освобождает
старый `.exe` и позволяет удалить каталог предыдущего релиза. Порядок обновления:
`--uninstall` (старый каталог) → `--install`/`--regserver` (новый каталог) →
`--unregserver` (старый, если нужно).

## Поведение при обрыве связи

- `TunnelClient.exe` автоматически переподключается к `TunnelServer.exe` с интервалом `ReconnectIntervalMs`.
- Пока связи нет, всем тегам выставляется качество `OPC_QUALITY_COMM_FAILURE` (`0x18`).
- После переподключения клиент заново получает список тегов, регистрирует их в LightOPC и повторно подписывается.
- `TunnelServer.exe` обслуживает одно TCP-подключение одновременно; при подключении нового клиента предыдущее закрывается.

## Запись значений

Запись из SCADA перехватывается LightOPC (write callback), передаётся на сервер сообщением `MSG_WRITE_REQ` и выполняется через `IOPCSyncIO::Write`. Результат возвращается в SCADA сообщением `MSG_WRITE_RESP`.

## Ограничения

- Трафик TCP не шифруется и не аутентифицируется — туннель рассчитан на доверенную сеть. При необходимости используйте VPN/туннель на уровне ОС.
- Поддерживаются базовые типы `VARIANT`: `VT_I1`, `VT_UI1`, `VT_I2`, `VT_UI2`, `VT_I4`, `VT_UI4`, `VT_R4`, `VT_R8`, `VT_BOOL`, `VT_BSTR`, `VT_DATE` (и `VT_EMPTY`).
- Массивы и пользовательские типы `VARIANT` не передаются.

## Диагностика

Лог-файлы создаются рядом с `.exe`: `TunnelServer.log`, `TunnelClient.log`, `TunnelSetup.log`. Уровень подробности задаётся `LogLevel` в соответствующем `.ini`.

С v1.1.4 файл лога открывается по абсолютному пути от каталога `.exe` с `FILE_SHARE_READ | FILE_SHARE_WRITE` до чтения `.ini`, LightOPC и регистрации COM (а `TunnelSetup.log` — до `WSAStartup`/`CoInitializeEx` и диалога), записи сбрасываются на диск (`FlushFileBuffers`/`LogFlush`) на старте, подключении, подписке, обрыве, таймауте и закрытии сокета — лог можно открыть и читать, не останавливая службу. В `INFO` видны `Log opened`, `Recv/Send frame type=... payload=... bytes`, `Subscribe request/completed`, `Subscribe ACK from server`, `Browse response decoded`, `Browse cache hit/updated`, `Data change: ... mapped/missed/good/bad`, а в `DEBUG` — heartbeat и подробности по тегам.

## Версии и контрольные суммы (v1.1.4)

Таблица SHA256 для релиза v1.1.4 (канонические ItemID и структурированный
browse-ответ, отказ от коротких имён в `AddItems`, диагностика ошибок
`AddItems`, явная иерархия `MSG_BROWSE_RESP_TREE`, ранний лог с общим чтением,
`MSG_SUBSCRIBE_ACK` и исправленный порядок callback подписки, диагностика
соединения/данных, таймаут 45 с и кэш Browse 30 с в
`TunnelSetup`/`TunnelServer`, сводка `pErrors`, геометрический рост списков
LightOPC; PE подсистема 5.00, `check_w2k_compat.py` PASSED):

| Ассет | SHA256 | Примечание |
|-------|--------|------------|
| `opcda-tunnel-1.1.4-source.zip` | см. `SHA256SUMS.txt` в ассетах релиза | исходный код релиза |
| `opcda-tunnel-1.1.4-win32.zip` | см. `SHA256SUMS.txt` в ассетах релиза | сборка для Windows |
| `TunnelServer.exe` | `047ac099936ac98f085be48e5a969e089622c6cfe81e2310d0ffc59d86fc229f` | PE32/i386, подсистема 5.00, W2K-совместимый |
| `TunnelClient.exe` | `aaca1f9cbdffb9ba59ce3e759b71bf58bb19c7cfced4266b4933491667a14c49` | PE32/i386, подсистема 5.00, W2K-совместимый |
| `TunnelSetup.exe` | `38af7925c920bbccbb8897ef27f0c83fada34817f7ab457d817e8c225a4b4acb` | PE32/i386, GUI, подсистема 5.00 |

> **Примечание:** контрольные суммы архивов перечислены в файле `SHA256SUMS.txt`,
> который приложен к каждому [GitHub Release](https://github.com/fwtbt-dead/opcda-tunnel/releases).
> В v1.1.4 пересобраны все три `.exe`, так как изменился общий код протокола.

## Известные проблемы и дорожная карта

### Известные проблемы

1. **Разделитель ветвей должен совпадать с сервером.** Если `BranchSep` не равен
   разделителю ItemID удалённого OPC-сервера, дерево вырождается в плоский список
   (полные ItemID в `Available Tags`). В поставляемом `client.ini` v1.1.4 задано
   `.` для Zond2006 (`Зонд.Значение.Репер...`); для серверов с `/` укажите
   `BranchSep=/` и перезапустите `TunnelClient.exe`.
2. **Кириллица в ItemID.** Протокол передаёт UTF-8. Отображение зависит от OPC-клиента
   (MatrikonOPC Explorer, SCADA): часть клиентов не показывает Unicode-имена.
3. **Одно TCP-подключение.** `TunnelServer.exe` обслуживает одного клиента одновременно.
4. **Старые теги после смены набора на сервере.** LightOPC не имеет API удаления тега,
   поэтому теги, исчезнувшие на удалённом сервере, остаются в пространстве имён до
   перезапуска `TunnelClient.exe` (значение `COMM_FAILURE`). Перезапуск очищает дерево.

### Дорожная карта

- Проверка в MatrikonOPC Explorer на стенде с Zond2006: раскрытие ветвей, фильтр, добавление тега и отсутствие `0xC0040007` при `AddItems`.
- Удаление устаревших тегов при переподключении (нужен API `loRemoveRealTag` в LightOPC).
- Поддержка `IOPCBrowse` (OPC DA 3.0) на стороне клиента, если потребуется клиентам.
- Минимизация аллокаций при повторных открытиях окна выбора тегов.

## Лицензия

Компонент **LightOPC** (`third_party/lightopc/`) и библиотека **unilog** (`third_party/unilog/`) разработаны Тимофеем Бондаренко и Костей Воловичем (проект Lab43) и предоставляются под **GNU LGPL v2.1** (см. файл `LICENSE`). При распространении бинарников со статической линковкой LightOPC необходимо предоставлять исходный код LightOPC (включая модификации) и копию лицензии LGPL.

Заголовки OPC Foundation (`third_party/opc/`, `opcerror.h` и др.) — copyright The OPC Foundation (1997–2003), все права защищены. Используются в рамках License Grant спецификации OPC; распространение бинарников, содержащих скомпилированные символы из этих заголовков, требует отдельного согласия OPC Foundation.

Собственный код проекта (`TunnelClient/`, `TunnelServer/`, `TunnelSetup/`, `Common/`, `scripts/`) не имеет заявленной лицензии в исходниках. Перед публичным релизом необходимо зафиксировать лицензию проекта и проставить копирайтные заголовки. Подробности — в `THIRD_PARTY_NOTICES.md`.
