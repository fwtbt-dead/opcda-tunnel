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
BranchSep=/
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
BranchSep=/
LogLevel=2
```

- `ServerIp`/`ServerPort` — адрес `TunnelServer.exe`;
- `LocalProgId` — ProgID, под которым регистрируется локальный OPC DA сервер;
- `ReconnectIntervalMs` — пауза между попытками переподключения;
- `BranchSep` — разделитель ветвей иерархии тегов (по умолчанию `/`). Должен совпадать с разделителем ItemID удалённого OPC-сервера. Пустое значение — плоский список.
- `LogLevel` — как на сервере.

Пути к `.ini` и лог-файлам определяются относительно каталога `.exe` (через `GetModuleFileNameA`).

## Иерархия тегов (`Available Tags`)

`TunnelClient.exe` строит дерево из полных ItemID удалённого сервера:

- **displayName** (сегмент ветки/листа) — то, что видит SCADA в `Available Tags` и в дереве;
- **fullItemId** — исходный ItemID сервера, который уходит в `AddItems`, подписку и сообщения `MSG_SUBSCRIBE_REQ` / `MSG_WRITE_REQ`.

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
Sent subscribe request for 7848 tags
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
- «Просмотр тегов»: `MSG_BROWSE_REQ` → `MSG_BROWSE_RESP` (список тегов сервера);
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

Лог-файлы создаются рядом с `.exe`: `TunnelServer.log`, `TunnelClient.log`. Уровень подробности задаётся `LogLevel` в соответствующем `.ini`.

## Версии и контрольные суммы (v1.1.2)

Таблица SHA256 для релиза v1.1.2 (иерархия тегов, дедупликация веток, разделение
displayName/fullItemId; PE подсистема 5.00, `check_w2k_compat.py` PASSED):

| Ассет | SHA256 | Примечание |
|-------|--------|------------|
| `opcda-tunnel-1.1.2-source.zip` | см. `SHA256SUMS.txt` в ассетах релиза | исходный код релиза |
| `opcda-tunnel-1.1.2-win32.zip` | см. `SHA256SUMS.txt` в ассетах релиза | сборка для Windows |
| `TunnelServer.exe` | `89b19a2204d9c965fda639d05ffee0aa94706bd4a5b75658838c6d751b00b550` | PE32/i386, подсистема 5.00, W2K-совместимый |
| `TunnelClient.exe` | `f21e6a6924215589909fad94743d71191231af8b253b6baacbe9320a41c86dec` | PE32/i386, подсистема 5.00, W2K-совместимый |
| `TunnelSetup.exe` | `98bb97d51745d9749874fa3cf5f7316e3cc3887fbd09ff41ad3a62be6c580ede` | PE32/i386, GUI, подсистема 5.00 |

> **Примечание:** контрольные суммы архивов перечислены в файле `SHA256SUMS.txt`,
> который приложен к каждому [GitHub Release](https://github.com/fwtbt-dead/opcda-tunnel/releases).
> `TunnelSetup.exe` не менялся с v1.1.0; пересобраны `TunnelClient.exe` и `TunnelServer.exe`.

## Известные проблемы и дорожная карта

### Известные проблемы

1. **Разделитель ветвей должен совпадать с сервером.** Если `BranchSep` не равен
   разделителю ItemID удалённого OPC-сервера, дерево вырождается в плоский список
   (полные ItemID в `Available Tags`). Проверьте фактический ItemID (например,
   `Zond.Value.Reper...` → `BranchSep=.`) и перезапустите `TunnelClient.exe`.
2. **Кириллица в ItemID.** Протокол передаёт UTF-8. Отображение зависит от OPC-клиента
   (MatrikonOPC Explorer, SCADA): часть клиентов не показывает Unicode-имена.
3. **Одно TCP-подключение.** `TunnelServer.exe` обслуживает одного клиента одновременно.
4. **Старые теги после смены набора на сервере.** LightOPC не имеет API удаления тега,
   поэтому теги, исчезнувшие на удалённом сервере, остаются в пространстве имён до
   перезапуска `TunnelClient.exe` (значение `COMM_FAILURE`). Перезапуск очищает дерево.

### Дорожная карта

- Проверка в MatrikonOPC Explorer на стенде: раскрытие ветвей, фильтр, добавление тега.
- Удаление устаревших тегов при переподключении (нужен API `loRemoveRealTag` в LightOPC).
- Поддержка `IOPCBrowse` (OPC DA 3.0) на стороне клиента, если потребуется клиентам.
- Минимизация аллокаций при повторных открытиях окна выбора тегов.

## Лицензия

Компонент **LightOPC** (`third_party/lightopc/`) и библиотека **unilog** (`third_party/unilog/`) разработаны Тимофеем Бондаренко и Костей Воловичем (проект Lab43) и предоставляются под **GNU LGPL v2.1** (см. файл `LICENSE`). При распространении бинарников со статической линковкой LightOPC необходимо предоставлять исходный код LightOPC (включая модификации) и копию лицензии LGPL.

Заголовки OPC Foundation (`third_party/opc/`, `opcerror.h` и др.) — copyright The OPC Foundation (1997–2003), все права защищены. Используются в рамках License Grant спецификации OPC; распространение бинарников, содержащих скомпилированные символы из этих заголовков, требует отдельного согласия OPC Foundation.

Собственный код проекта (`TunnelClient/`, `TunnelServer/`, `TunnelSetup/`, `Common/`, `scripts/`) не имеет заявленной лицензии в исходниках. Перед публичным релизом необходимо зафиксировать лицензию проекта и проставить копирайтные заголовки. Подробности — в `THIRD_PARTY_NOTICES.md`.
