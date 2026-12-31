# CHANGELOG / Release Notes — opcda-tunnel v1.1.5

## v1.1.5 — исправление 0xC0040008, UTF-8 Zond/Valves, отмена операций и остановка службы без 1053

### Профиль стенда v1.1.5

- `Zond2006.OPCServer_1.1` + локальный сервер `LightOPC` (`TunnelClient.exe`):
  **15 696 тегов** — по **7 848** под корнями `Zond` и `Зонд`.
- `DATA_CHANGE` приходит с качеством **`0x00C0`** (`OPC_QUALITY_GOOD`).
- Совместимость: **Windows 2000 SP4 x86** и **Windows XP SP3 x86**,
  PE32/i386, подсистема `5.00`, MinGW-w64 i686 win32-thread, C++98.
- Ветки `Zond`/`Зонд`, `Valves.*` и `excludeBranches`
  (`BrowseExcludeBranches`) проверены в MatrikonOPC Explorer.

### Симптомы на стенде

- `TunnelClient`/LightOPC возвращал `0xC0040008` (`OPC_E_INVALIDITEMID`) для
  тегов, созданных с `VT_EMPTY`/`loTF_EMPTY`, до прихода первого обновления.
- Смешанные Latin/Cyrillic `ItemID` (UTF-8 + CP1251) искажались при
  преобразовании в UTF-16/`BSTR`, из-за чего часть тегов `Valves.*` не
  находилась.
- Кириллица в конфигах, `ItemID`, ветках и логах отображалась как mojibake
  (`C7 EE ED E4` читалось как «онд»); CP1251-строки смешивались с UTF-8.
- При обрыве клиента (`socket error=10053`/`10054`) сервер продолжал батчи
  `AddItems`/`SetActiveState` и `DATA_CHANGE` для старого поколения; старое
  поколение с 141 092 тегами (шаг 100, задержка 2000 мс) блокировало новое
  подключение и `BROWSE_REQ`/`BROWSE_RESP_TREE`.
- `net stop OpcDaTunnelServer` завершался ошибкой `1053` (служба не ответила на
  запрос остановки вовремя), так как основной поток был занят COM-вызовами
  OPC-сервера.

### Исправлено

- **`0xC0040008` в `TunnelClient` (`c3864f9`).** Начальное значение тега
  LightOPC создаётся с конкретным `VARTYPE = VT_R8` вместо `VT_EMPTY`;
  `Data change` заменяет тип реальным значением. Добавлены диагностика
  `AskItemID` и поиск mixed/recovered `ItemID`.
- **Нормализация смешанных Latin/Cyrillic `ItemID` (`248b7ea`).** Потоковые
  `NormalizeIncomingUtf8` (валидный UTF-8 сохраняется побайтно, невалидные
  байты CP1251 конвертируются по одному) и `Utf8ToWideStrict` (строгий
  UTF-8 → UTF-16 без lossy-подстановок). Для первого тега с `Valves.` пишутся
  hex-дампы `itemId`/`browseName` и сегментов пути до и после нормализации.
- **Единая UTF-8-нормализация серверных строк (`32e687a`).** Конфиги
  `server.ini`, `ItemID`, `browseName`, сегменты путей и
  `BrowseExcludeBranches` нормализуются в UTF-8 без double-encoding; исключения
  применяются и в Browse, и в Subscribe (включая `SubscribeMode=all`) с
  сохранением исходных 1-based handles клиента. Ветвление Zond2006
  (`Zond`/`Зонд`, `Valves.*`) подтверждено в MatrikonOPC Explorer.
- **UTF-8-логи без BOM (`28dc0ec`).** `TunnelServer.log` и `TunnelClient.log`
  пишутся в UTF-8 без BOM с общим чтением и `FlushFileBuffers`; при старте
  существующий лог всегда переименовывается в `.old`, чтобы старые
  CP1251/BOM-строки не смешивались с новыми.
- **Отмена операций при обрыве/смене `generation` (`14b8ac0`).** Введены
  `g_sessionDead`, `IsSessionCancelled`, `IsBrowseCancelled`, `CancelSleep` и
  `SetComOp`. Проверка отмены выполняется до и после каждого батча `AddItems`
  и `SetActiveState`, внутри пауз/backoff, в циклах `Browse`
  (`ListBranches`, `BrowseHierarchy`) и в `OnDataChange`. Первая ошибка
  `send`/`recv` (включая `10053`/`10054`), закрытие peer, смена
  `connection generation` или запрос остановки помечают сессию мёртвой и
  немедленно прекращают батчи; старые поколения не блокируют новый accept и
  `BROWSE_REQ`/`BROWSE_RESP_TREE`.
- **Остановка службы без `1053` (`14b8ac0`).** `ServiceCtrlHandler` по
  `SERVICE_CONTROL_STOP`/`SHUTDOWN` выставляет `g_stop` и `g_stopEvent`,
  помечает сессию мёртвой, делает `shutdown(SD_BOTH)` активного и слушающего
  сокетов (пробуждение `recv`/`send`/`select`), а также обновляет
  `SERVICE_STOP_PENDING` с `dwWaitHint` и растущим `dwCheckPoint`.
  `ServiceStopWatchdog` раз в 5 секунд логирует удерживающий остановку
  COM-вызов (`AddItems`, `SetActiveState`, `Browse`, `RemoveItems`,
  `Init/Shutdown`), диапазон батча и время ожидания. При остановке
  `RemoveItems` пропускается, группу освобождает `engine.Shutdown()`.
- **Дополнительно в ветке 1.1.5.** `SubscribeMode` (`all`/`filtered`/`demand`),
  `BrowseOnConnect`, `BrowseExcludeBranches`, `ExcludeItems`,
  `ExcludeItemPatterns`, `ExcludeItemsFile` (`exclude_items.txt`), прогрев и
  TTL-кэш Browse, адаптивные батчи `AddItems`/`SetActiveState`, quarantine с
  backoff, троттлинг повторяющихся логов, keepalive/переподключение с backoff,
  `TunnelSetup` для настройки исключений и управления службами
  (`81e4321`, `5e66a14`, `5371650`).

### Что проверять в логах

При эмуляции обрыва во время `SetActiveState` (`TunnelServer.log`):

- `recv frame failed on client socket: error=...; session marked dead` или
  `send frame type=... failed: socket error=10053/10054 ...; marking session dead`;
- `Subscribe cancelled before/after SetActiveState batch [a..b): generation=...
  sessionDead=1 stop=0`;
- `Subscribe aborted during SetActiveState: generation=... added=... of ...`;
- отсутствие новых `Calling IOPCItemMgt::SetActiveState batch ...` для старого
  поколения и `Drop data change: session dead` вместо повторных отправок;
- новое подключение с `connection=<N+1>` обслуживает `BROWSE_REQ` без ожидания
  старого поколения.

При `net stop` (`TunnelServer.log`):

- `Subscribe cancelled ... stop=1` / `Drop data change: session dead/stopping`;
- `Shutdown requested: skipping RemoveItems for connection=... (engine.Shutdown
  releases the group)`;
- `TunnelClient cleanup complete` и `TunnelServer stopped`;
- при занятом COM-вызове — `Shutdown waiting: thread=main COM
  op=SetActiveState|AddItems|Browse batch=[a..b) busy=... ms (stop=1
  sessionDead=1)` не реже раза в 5 секунд;
- служба переходит в `SERVICE_STOPPED` без `1053`.

### Известные ограничения и хвосты

- **Расхождение `generation` в логе `AddItems`.** `Subscribe request`/ACK
  используют `subscription generation`, а строки `AddItems`/`SetActiveState` —
  `connection generation`; несовпадение чисел в логе ожидаемо.
- **UTF-8 в просмотрщиках логов.** Логи пишутся в UTF-8 без BOM; старые
  редакторы/консоли Windows XP с CP1251/CP866 показывают кириллицу как
  «кракозябры» — нужен редактор с поддержкой UTF-8.
- Синхронный COM-вызов зависшего OPC-сервера нельзя прервать извне:
  отмена срабатывает между батчами; watchdog только фиксирует операцию и время
  ожидания.
- Живая проверка сценария `net stop` и обрыва `10053` на XP SP3 с реальным
  `Zond2006.OPCServer_1.1` выполняется пользователем по чек-листу выше.

### Бинарники

| Файл | SHA256 |
|------|--------|
| `TunnelServer.exe` | `88fdf282e568d93bb8b3f5bc78b38786c5f263355a6e9bfd79013607d394e571` |
| `TunnelClient.exe` | `c0e150c539e6cd389510bbd857fff1870420943c0025a0feb11e0aefc5488afe` |
| `TunnelSetup.exe` | `45864336b14080470c2259f9a72fb6a1e2554c86335ce95eaae847866c24c3c2` |

`check_w2k_compat.py`: PASSED для всех трёх `.exe` (PE32/i386, подсистема 5.00,
`RESULT: OK`).

### SHA256 опубликованных архивов

Контрольные суммы `opcda-tunnel-1.1.5-win32.zip` и
`opcda-tunnel-1.1.5-source.zip` публикуются в `SHA256SUMS.txt`, приложенном к
GitHub Release `v1.1.5` (архив не может содержать собственный SHA256).

---

## v1.1.4 — канонические ItemID, структурированный browse и диагностика AddItems

### Профиль стенда v1.1.4

- Zond2006.OPCServer_1.1: **15 696 тегов** — по **7 848** под корнями `Zond`
  и `Зонд`.
- `DATA_CHANGE` приходит с качеством **`0x00C0`** (`OPC_QUALITY_GOOD`).
- Оба корня и промежуточные ветки сортировки должны отображаться в
  `OPC.TunnelClient`; `AddItems`/`SetActiveState` не должны давать скрытых
  `pErrors`.

### Симптом на стенде

При подписке на теги Zond2006.OPCServer_1.1 `IOPCItemMgt::AddItems` возвращал
`0xC0040007` (`OPC_E_INVALIDITEMID`) для части тегов. В логе v1.1.3 было по
одной строке `AddItems failed for '...'` на каждый тег, а дерево тегов могло
содержать дубликаты представлений сортировки.

### Причина

1. При неудаче `GetItemID()` на плоском проходе `BrowseFlat` старый
   `AddBrowseItem` подставлял в качестве ItemID короткое имя листа
   (`1 шлз КТ2`). Такое имя не является полным ItemID Zond и не принимается
   `AddItems`.
2. Плоский и иерархический обходы сохраняли один и тот же тег под разными
   короткими/полными вариантами, а несколько представлений сортировки
   возвращали дубликаты полных ItemID. Счётчики имён и ItemID были смешаны.
3. Клиент использовал одну строку и для отображения, и для `AddItems`; формат
   `MSG_BROWSE_RESP` не передавал короткое `browseName` отдельно от полного
   `itemId`.
4. `LogMessage` на каждый неудачный тег создавал тысячи строк лога.

### Исправлено

- **Никогда не подменять ItemID коротким именем.** Сервер принимает только
  канонический полный ItemID, полученный из `OPC_FLAT` с проверкой корневого
  префикса либо из `GetItemID()`. Если полный путь не получен, имя пропускается
  и учитывается в `skipped`, а не отправляется в `AddItems`.
- **Раздельные счётчики.** Имена листьев (`leafNames`), повторы имён
  (`duplicateNames`), ветки (`branchesVisited`), дубликаты веток и дубликаты
  канонических ItemID считаются отдельно. Подписка уникальна по точному
  каноническому `itemId`; разные полные ItemID не склеиваются.
- **Структурированный ответ просмотра.** Добавлен `MSG_BROWSE_RESP_ITEMS = 8`
  с парами `(itemId, browseName)`; клиент запрашивает его однобайтовым
  payload `TUNNEL_BROWSE_REQ_ITEMS`. Старый `MSG_BROWSE_RESP` (список строк)
  сохранён для совместимости со старыми клиентами и серверами.
- **Раздельные displayName и fullItemId на клиенте.** `browseName` используется
  только для подписи листа в дереве. В `MSG_SUBSCRIBE_REQ` и `ADD/WRITE`
  уходит исходный полный `itemId` без обрезки, сворачивания пробелов и
  перекодировки: `1ДЭ01     КП0`, `Два бита / Краны` и кириллица сохраняются
  побайтно.
- **Явная иерархия дерева вместо реконструкции по ItemID.** Добавлен
  `MSG_BROWSE_RESP_TREE = 10` и запрос `TUNNEL_BROWSE_REQ_TREE`. Сервер при
  иерархическом обходе сохраняет для каждого листа реальный путь веток и
  передаёт его сегментами (`tree paths`, `path updates`); клиент строит из
  этого display-путь LightOPC. Поэтому оба корня `Zond`/`Зонд`,
  промежуточные ветки сортировки и имена с `/` (`Два бита / Краны`) не зависят
  от разбиения `itemId` по `BranchSep`. Для старых серверов/клиентов и
  flat-only тегов сохранён fallback: `MSG_BROWSE_RESP_ITEMS` и разбиение
  `itemId` по `BranchSep`. `fullItemId` и mapping `handle/tagId` не меняются:
  подписка по-прежнему отправляет канонические ItemID.
- **Корневые алиасы `Zond`/`Зонд`.** Ключ посещённых веток теперь включает
  display-путь, а не только канонический ItemID ветки. Если `Zond` и `Зонд`
  резолвятся в один и тот же canonical ID, второй корень больше не
  пропускается. После обхода каждого корня позиция Browse принудительно
  возвращается в root. Явный путь корневого алиаса принимается, даже если
  `ItemID` начинается с другого написания корня. В лог добавлены
  `Root branch[...]: display=... canonical=...`; клиент печатает
  `Tag tree root['...']: N tags`.
- **Сводка `pErrors`.** Для `IOPCItemMgt::AddItems` и
  `IOPCItemMgt::SetActiveState` сервер пишет компактную строку
  `AddItems pErrors: N of M failed, first=0x...` /
  `SetActiveState pErrors: ...` (или `0 of M failed`), даже если массивы
  ошибок вернулись непустыми.
- **Роли соединений.** Короткая проверка TCP в `TunnelSetup` логируется как
  `role=probe` (heartbeat + немедленное закрытие), основной канал
  `TunnelClient` — как `role=session`, чтобы probe/heartbeat не смешивались с
  рабочей сессией.
- **`BranchSep`.** В поставляемом `TunnelClient/client.ini` установлено
  `BranchSep=.` для Zond2006. Слэш внутри имени ветки (`Два бита / Краны`)
  больше не воспринимается как разделитель пути при `BranchSep=.`.
- **Диагностика `AddItems`.** Вместо WARN на каждый тег сервер пишет сводку по
  кодам HRESULT и первые 20 примеров с `itemId`, hex-байтами UTF-8 и
  представлением в ACP. Опциональный предварительный `ValidateItems` не
  вызывается, чтобы не удваивать нагрузку на OPC-сервер.
- **LightOPC `loEnum::grow_list`.** Список растёт геометрически, а не по 4
  слота: для 16 тыс. тегов это убирает тысячи `realloc` при
  `BrowseOPCItemIDs()` и ускоряет просмотр на старых машинах.
- **Диагностика просмотра.** Сервер логирует `Browsed ... tags ...`,
  `Sending browse response: ... bytes (structured=...)`, ошибки отправки кадра
  с WSA-кодом и размером payload; клиент — `Browse response: ... names,
  ... unique ItemIDs, ... duplicates` и `Tag tree: registered ...`.
- **Ранний лог с общим чтением.** `TunnelClient.exe`/`TunnelServer.exe`
  открывают `TunnelClient.log`/`TunnelServer.log` по абсолютному пути от
  каталога `.exe` (`GetModuleFileNameA`/`GetFullPathNameA`) через
  `CreateFileA(FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE)` до
  `LoadConfig()`, инициализации LightOPC и регистрации COM-класса. Каждая
  запись завершается `FlushFileBuffers`, добавлен `LogFlush()` на старте,
  подключении, подписке, обрыве и таймауте; лог можно читать во время работы.
- **`TunnelSetup.exe` / «Просмотр тегов».** `TunnelSetup.log` открывается рядом
  с `.exe` с общим чтением до `WSAStartup`, `CoInitializeEx` и создания
  диалога. Перед отправкой `MSG_BROWSE_REQ`, при каждом принятом кадре, при
  таймауте и перед/после `closesocket` вызывается `LogFlush()`, поэтому причина
  `Таймаут ожидания MSG_BROWSE_RESP.` остаётся в файле даже при закрытии GUI.
  Ожидание ответа увеличено с 8 до 45 с: первый обход Zond2006 занимает
  12–13 с, и раньше окно закрывало сокет, пока сервер ещё строил
  `MSG_BROWSE_RESP` (сервер получал `10054` на кадре типа 3). Для повторных
  просмотров `TunnelServer` кэширует результат Browse на 30 с
  (`Browse cache hit/updated`), а в логе отключения появились `frames=` и
  `duration=` — так видно короткие пустые probe-подключения.
- **Подтверждение подписки и порядок callback.** Добавлен
  `MSG_SUBSCRIBE_ACK = 9` (payload — три little-endian `uint32`:
  `requestedCount`, `addedCount`, `success 0/1`). Сервер снимает старую
  подписку при выключенном флаге, затем включает `g_clientSubscribed` **до**
  `AddItems()`/`SetActiveState()` (LightOPC вызывает `OnDataChange` синхронно
  при активации), отправляет ACK; старые клиенты неизвестный тип игнорируют,
  новый клиент только логирует ACK и не требует его. Если ни один тег не
  добавлен, подписка считается неуспешной (`success=0`).
- **Диагностика соединения, сокетов и данных.** Кадры и ошибки сокета логируются
  с типом/именем, размером payload, WSA-кодом и поколениями соединения/подписки;
  устаревшие callback'и после переподключения отбрасываются по поколению.
  Клиент считает `Zond.*` и `Зонд.*` в ответе browse, печатает первые 5
  отображений `handle/display/fullItemId/tagId`, сводку
  `Data change: ... mapped/missed/good/bad/transitions`, первые 6 значений и до
  60 переходов качества, а при обрыве отменяет pending write и выставляет
  `COMM_FAILURE`.

### Проверено офлайн

- `browse_test_v2` (mock Zond2006 с кириллицей, слэшем в имени ветки,
  пятью пробелами, короткими именами flat-обхода, дубликатами сортировки и
  ранней остановкой): `flat=1 total=4 ... skipped=2 ... deepVisited=0`,
  `TEST PASSED`; для `FullA1`, `FullA2`, `FullB` проверены точные явные пути
  (`tree paths`), flat-only тег остался без явного пути.
- `client_tree_test` (сборка с реальным `TunnelClient/main.cpp`):
  path `Зонд.Значение.Репер.Дискретные по числу бит.Два бита / Краны.1 шлз КТ2`
  и отдельные корни `Zond`/`Зонд` — `CLIENT TREE TEST PASSED`.
- `root_alias_test`: два корня с одинаковым canonical ID ветки (`Zond`/`Зонд`)
  обходятся оба, дают два разных display-пути — `TEST PASSED`.
- `browse_test` (масштаб 16037 тегов, 8189 flat + 7848 hierarchy, повторы
  имён и ранняя остановка):
  `flat=8189 total=16037 names=23885 dupNames=109872 dupIds=7848 branches=2
  aborted=0`, `TEST PASSED`.
- Протокол с фейковым сервером: структурированный ответ из 4 записей с
  точным `1ДЭ01     КП0` и `Два бита / Краны` дал 3 уникальных ItemID
  (1 точный дубликат схлопнут) и побайтно совпал в `MSG_SUBSCRIBE_REQ`;
  старый сервер с `MSG_BROWSE_RESP` по-прежнему принимается клиентом
  (16037 тегов).
- `protocol_test` (текущая сборка `Common/TunnelProtocol`): значения типов
  кадров 1–7 сохранены, legacy `MSG_BROWSE_RESP` (список строк), payload и
  loopback-кадр `MSG_SUBSCRIBE_ACK`, новый `MSG_BROWSE_RESP_TREE` с явными
  сегментами пути — `PROTOCOL TEST PASSED`.
- `browse_test`/`browse_test_v2` пересобраны с новым `TunnelServer/main.cpp`
  и `OpcEngine::Subscribe(tags, removeExisting, addedCount)` — оба
  `TEST PASSED`.
- Нагрузочный фейковый сервер: 16038 структурированных записей
  (16037 уникальных) — кадр 1 100 436 байт (< лимита 64 МБ), клиент
  зарегистрировал все 16037 тегов и отправил подписку; дубликат схлопнут.
- `scripts/check_w2k_compat.py`: PASSED для всех трёх `.exe` (PE32/i386,
  подсистема 5.00, без XP+/post-W2K импортов).
- `TunnelSetup.exe` собран с новым ранним логом, ожиданием 45 с и `LogFlush()`;
  `TunnelServer.exe` — с TTL-кэшем Browse 30 с и полями `frames/duration` в
  логе отключения.

### Чек-лист проверки дерева в MatrikonOPC Explorer

1. Подключиться к `OPC.TunnelClient` и раскрыть корни `Zond` и `Зонд` — оба
   должны присутствовать и содержать одинаковую структуру веток, а не один
   плоский список.
2. Проверить путь сортировки: `Зонд → Значение → Репер →
   Дискретные по числу бит → Два бита / Краны`; узел `Два бита / Краны`
   должен быть **одной** веткой, а не двумя.
3. Добавить тег из глубины дерева: `Quality = Good`, есть значение и время;
   в `TunnelClient.log` — `Tag tree paths: explicit from remote browse=...`,
   в `TunnelServer.log` — `Sending browse response: ... format=tree` и
   `AddItems pErrors: 0 of ... failed`.
4. Проверить повторный Browse — в `TunnelServer.log` ожидается
   `Browse cache hit`, а не повторный `Browsed ...`.
5. Оборвать связь: клиент должен переподключиться, заново получить
   `format=tree`, восстановить `Good`; в логах не должно быть циклических
   `frame type=3`/`10054`.

### Ожидает проверки на стенде

Проверка с реальным `Zond2006.OPCServer_1.1` и MatrikonOPC Explorer на
стенде (раскрытие ветвей, фильтр, добавление тега, отсутствие
`0xC0040007` в `TunnelServer.log`, ранние строки `TunnelClient.log`/
`TunnelServer.log`, `TunnelSetup.log` при «Просмотре тегов» без
`Таймаут ожидания MSG_BROWSE_RESP.`, `Browse cache hit` при повторном
просмотре, `Subscribe ACK`, переход тега из `Bad, non-specific` в
`Good` с значением и временем, переподключение без потери подписки) — должна
быть выполнена пользователем: локально Zond/Matrikon недоступны.

### Бинарники

| Файл | SHA256 |
|------|--------|
| `TunnelServer.exe` | `047ac099936ac98f085be48e5a969e089622c6cfe81e2310d0ffc59d86fc229f` |
| `TunnelClient.exe` | `aaca1f9cbdffb9ba59ce3e759b71bf58bb19c7cfced4266b4933491667a14c49` |
| `TunnelSetup.exe` | `38af7925c920bbccbb8897ef27f0c83fada34817f7ab457d817e8c225a4b4acb` |

`check_w2k_compat.py`: PASSED (PE32/i386, подсистема 5.00).

### SHA256 опубликованных архивов

Архив не может содержать собственный SHA256, поэтому итоговые значения
архивов публикуются здесь и в `SHA256SUMS.txt` (файлы внутри архива содержат
SHA256 исполняемых файлов и ссылку на этот раздел):

| Архив | SHA256 |
|-------|--------|
| `opcda-tunnel-1.1.4-win32.zip` | `72e76080bae13880f7e77617bfa40e36e77b33ae1a0c229c8795d41961b002f1` |
| `opcda-tunnel-1.1.4-source.zip` | `9b4cfa371d481810291d6aa17e445813131f44d2034496041a46b432d51fce84` |

---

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
