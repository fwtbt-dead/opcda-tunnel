# FAQ — opcda-tunnel v1.1.5 (Частые вопросы и ошибки)

## `0xC0040008` (`OPC_E_INVALIDITEMID`) в `TunnelClient` / LightOPC

**Симптом:** в `TunnelClient.log` или в SCADA теги отклоняются с
`0xC0040008` (`AddItems`/`ValidateItems`) до прихода первого `DATA_CHANGE`,
хотя `Browse` вернул корректные полные ItemID.

**Причина:** тег LightOPC создавался с `VT_EMPTY`, получал признак
`loTF_EMPTY` и не принимался OPC-клиентом, пока не придёт реальное значение.

**Исправлено в v1.1.5 (`c3864f9`).** Начальное значение тега создаётся как
`VT_R8` (0.0), а первое `DATA_CHANGE` заменяет тип и значение через
`VariantCopy`. В логе ищите `Valves tag BEFORE/AFTER normalize` и отсутствие
`0xC0040008` в `AddItems pErrors`; при ошибке пришлите `AddItems failure[...]`
(`hr`, `itemId`, `hex`, `acp`).

## Смешанные Latin/Cyrillic ItemID и `Valves.*`

**Симптом:** часть тегов (например, `Valves.*`) не находится или приходит с
искажёнными байтами, если удалённый сервер отдаёт смесь UTF-8 и CP1251.

**Исправлено в v1.1.5 (`248b7ea`).** В `TunnelClient`:
- `NormalizeIncomingUtf8` сохраняет валидный UTF-8 побайтно, а невалидные
  байты CP1251 конвертирует по одному в UTF-8 (без double-encoding);
- `Utf8ToWideStrict` выполняет строгое UTF-8 → UTF-16 без lossy-подстановок;
- для первого тега с `Valves.` в лог пишутся строки
  `Valves tag BEFORE normalize` / `Valves tag AFTER normalize` с hex-дампами
  `itemId`, `browseName` и сегментов пути.

Если тег всё ещё не найден, пришлите эти строки из `TunnelClient.log` и
`Browse response decoded`/`AskItemID` из `TunnelServer.log`.

## Как исключить ветки (`excludeBranches`)

**Симптом:** нужно не обходить и не подписывать ветки `ADB`, `АБД`,
`Асинхронные данные`, `Async data` (или другие), чтобы уменьшить объём
Browse/подписки.

**Решение:** в `server.ini` задайте `BrowseExcludeBranches` — подстроки через
`;` или `,` (без учёта регистра ASCII), проверяются по полному `ItemID` и
каждому сегменту пути:

```ini
[Server]
BrowseExcludeBranches=ADB;АБД;Асинхронные данные;Async data
ExcludeItems=
ExcludeItemPatterns=
ExcludeItemsFile=exclude_items.txt
```

Те же правила применяются и в Browse, и в Subscribe (включая
`SubscribeMode=all`), а `TunnelSetup.exe` при сохранении исключений
подставляет этот список по умолчанию и дополняет `exclude_items.txt` по
ошибкам `AddItems`. В логе сервера проверьте `Excluded ItemID cache rebuilt:
branch=... item=...` и `Subscribe filtering: ...` — handles клиента при этом
сохраняют исходные 1-based позиции.

## `net stop` завершается с ошибкой `1053` / служба долго останавливается

**Симптом:** `net stop OpcDaTunnelServer` возвращает `1053` («Служба не
ответила на запрос запуска или управления своевременно»), процесс остаётся
висеть в COM-вызове OPC-сервера.

**Исправлено в v1.1.5 (`14b8ac0`).** `ServiceCtrlHandler` по
`SERVICE_CONTROL_STOP`/`SHUTDOWN` выставляет `g_stop`/`g_stopEvent`, помечает
сессию мёртвой, вызывает `shutdown(SD_BOTH)` активного и слушающего сокетов и
сообщает `SERVICE_STOP_PENDING` с `dwWaitHint`/`dwCheckPoint`. Фоновый
`ServiceStopWatchdog` обновляет статус и раз в 5 секунд пишет в
`TunnelServer.log`, какой COM-вызов держит остановку:

```
Shutdown waiting: thread=main COM op=SetActiveState batch=[2000..4000) busy=5123 ms (stop=1 sessionDead=1)
```

Отмена срабатывает между батчами; если завис сам `Zond2006.OPCServer_1.1`
внутри одного синхронного COM-вызова, watchdog покажет операцию и батч, но
прервать такой вызов извне невозможно. В логе также ожидаются
`Subscribe cancelled ... stop=1`, `Shutdown requested: skipping RemoveItems
...`, `TunnelClient cleanup complete` и `TunnelServer stopped`.

## Обрыв `10053`/`10054` во время `SetActiveState` или `Browse`

**Симптом:** клиент отключился (`socket error=10053`/`10054`), а сервер
продолжает слать `DATA_CHANGE` и вызывает следующие батчи
`AddItems`/`SetActiveState` для старого поколения; новое подключение или
`BROWSE_REQ` ждёт завершения старого обхода.

**Исправлено в v1.1.5 (`14b8ac0`).** `IsSessionCancelled`/`IsBrowseCancelled`
проверяются до и после каждого батча, в паузах `CancelSleep` и в циклах
`Browse`; первая ошибка `send`/`recv` или смена `generation` помечает сессию
мёртвой (`g_sessionDead=1`), а новый accept сбрасывает её и выдаёт новое
поколение. В `TunnelServer.log` при обрыве ищите:

```
Subscribe cancelled after SetActiveState batch [...]: generation=... sessionDead=1 stop=0
Subscribe aborted during SetActiveState: generation=... added=... of ...
Browse cancelled (generation=... sessionDead=1 stop=0) after ... ms; partial result ... tags
```

После этого не должно быть новых `Calling IOPCItemMgt::SetActiveState batch`
для старого `generation`, а `OnDataChange` для мёртвой сессии пишет
`OnDataChange dropped: session dead/stopping` (не чаще раза в 5 с).

## Ошибка 0x800401F3 (CLASS_E_CLASSNOTAVAILABLE / не зарегистрирован ProgID)

**Симптом:** SCADA не может подключиться к `OPC.TunnelClient`, выдаёт `0x800401F3` или «Класс не зарегистрирован».

**Причины и исправление:**
1. `TunnelClient.exe` не зарегистрирован как COM-сервер. Выполните:
   ```bat
   TunnelClient.exe --regserver
   ```
   Затем проверьте в реестре `HKEY_CLASSES_ROOT\CLSID\{8F3C7A10-5B2E-4C9D-9A41-2D7E6B10C351}` и `HKEY_CLASSES_ROOT\OPC.TunnelClient\CLSID`.
2. Неправильный ProgID в `client.ini` не совпадает с тем, который указан в SCADA. Убедитесь, что `LocalProgId=OPC.TunnelClient` (или тот, который вы ввели в SCADA).
3. `TunnelClient.exe` не запущен. COM-сервер должен быть активен, чтобы SCADA могла подключиться.

## Ошибка доступа / права службы

**Симптом:** `TunnelServer.exe` или `TunnelClient.exe` не стартуют как служба, или не могут подключиться к OPC-серверу.

**Причины и исправление:**
1. Служба запускается от учётной записи без прав на доступ к OPC-серверу или к сети. Установите службу от подходящей учётной записи или запустите в консольном режиме для отладки:
   ```bat
   TunnelServer.exe --install
   TunnelServer.exe                 :: консольный режим для отладки
   ```
2. OPC-сервер требует интерактивной сессии. Некоторые легаси OPC DA серверы не работают из сервиса без профиля пользователя — в этом случае запускайте `TunnelServer.exe` в консоли под пользователем, у которого есть доступ к OPC-серверу.
3. Проверьте логи `TunnelServer.log` / `TunnelClient.log` (`LogLevel=2` или `3` в `.ini`).

## Брандмауэр / порт

**Симптом:** `TunnelClient` не может подключиться к `TunnelServer` (таймаут connect).

**Исправление:**
1. Откройте TCP-порт (по умолчанию `9000`, настраивается в `server.ini` — `Port`) на стороне `TunnelServer.exe` для входящих подключений.
2. Проверьте через `TunnelSetup.exe` → режим «Клиент» → «Проверить TCP».
3. Убедитесь, что `ServerIp`/`ServerPort` в `client.ini` совпадают с адресом и портом сервера.

## Плоский браузер вместо дерева тегов

Ожидаемый профиль Zond2006: **15 696 тегов** (по **7 848** под корнями
`Zond` и `Зонд`), качество данных `0x00C0`.

**Симптом:** MatrikonOPC Explorer (и другие OPC-клиенты) видят плоский список
из 7848 тегов вместо иерархии ветвей (`Зонд → Значение → Репер → …`).

**Причина и исправление:**
1. В v1.1.4 новый `TunnelClient` запрашивает `MSG_BROWSE_RESP_TREE` и строит
   дерево из явных сегментов пути удалённого browse, поэтому оба корня
   `Zond`/`Зонд`, ветки сортировки и имена с `/` сохраняются. Если в логе
   `Tag tree paths: explicit from remote browse=0`, значит подключён старый
   `TunnelServer` или сервер отдал legacy-ответ; тогда дерево строится
   разбиением ItemID по `BranchSep`.
   Если одного корня нет, проверьте в `TunnelServer.log` строки
   `Root branch[...]: display=... canonical=...` и
   `Root branch skipped as duplicate: ...`, а в `TunnelClient.log` —
   `Tag tree root['...']: N tags`. В этой сборке второй корень не должен
   отбрасываться только из-за совпадения canonical ID.
2. Для fallback-режима `BranchSep` в `client.ini` должен совпадать с
   разделителем ItemID удалённого OPC-сервера. Для Zond ItemID вида
   `Зонд.Значение.Репер...` укажите точку:
   ```ini
   BranchSep=.
   ```
   Пустое значение отключает иерархию (плоский список).
3. Проверьте в логе `TunnelClient.log` строки `Browse response: …`,
   `Tag tree: registered …` и `Tag tree paths: …`. Если `disambiguated` > 0 —
   разные полные ItemID совпали по короткому имени, к листьям добавлены
   суффиксы ` (2)`, ` (3)`.
4. Если удалённый сервер не поддерживает `OPC_NS_HIERARCHIAL`, туннель отдаёт
   плоский список — это ограничение сервера.

## Дубликаты веток в дереве

**Симптом:** два одинаковых узла вида `Zond.Value.Reper.For system numbers.РЕСТАРТЫ М`.

**Исправлено в v1.1.2.** Раньше LightOPC сравнивал имена через `_wcsicmp`
(C-locale, без кириллицы), а хвостовые пробелы/NBSP не нормализовались. Теперь
TunnelClient нормализует сегменты (trim, collapse пробелов, fold регистра для
ASCII/кириллицы/греческого) и дедуплицирует ветки по folded-ключу. Обновите
`TunnelClient.exe` и перезапустите его.

## Счётчик тегов меньше, чем на сервере (7832 вместо 7848)

**Исправлено в v1.1.2.** `loAddRealTagW()` возвращал `EEXIST` для имён,
совпадающих без учёта регистра, и старый клиент молча удалял такой тег.
Теперь при коллизии добавляется суффикс ` (2)`, ` (3)`, а полный ItemID
сохраняется для подписки. В логе должно быть:

```
Browse response: 7848 names, 7848 unique ItemIDs, 0 duplicates, 0 empty
Tag tree: registered 7848 new, 0 reused, 16 disambiguated, 0 failed, 0 skipped
Sent subscribe request for 7848 tags
```

Если `failed` > 0 — смотрите строки `ERROR` с `loAddRealTagW failed` (там указаны
display-имя, ItemID и код).

## Не удаляется папка старого релиза / служба не разрегистрируется

**Причина:** старый `TunnelClient.exe`/`TunnelServer.exe` всё ещё запущен как
служба или COM-сервер (LocalServer32). Windows держит `.exe` открытым, поэтому
каталог нельзя удалить. `DeleteService` без остановки только помечает службу.

**Порядок обновления служб (v1.1.5):**
```bat
:: из каталога СТАРОГО релиза
TunnelClient.exe --uninstall
TunnelClient.exe --unregserver
TunnelServer.exe --uninstall

:: из каталога НОВОГО релиза
TunnelServer.exe --install
net start OpcDaTunnelServer
TunnelClient.exe --install
TunnelClient.exe --regserver
net start OpcDaTunnelClient
```
`--uninstall` останавливает службу и ждёт `SERVICE_STOPPED` (до 20 с), а
`--install` для существующей службы останавливает старый процесс и переписывает
`ImagePath`. Служба сервера — `OpcDaTunnelServer`, клиента —
`OpcDaTunnelClient`; `TunnelSetup.exe` из нового каталога можно использовать
для настройки `.ini`, проверки TCP/просмотра тегов и кнопок
установки/запуска/остановки. Проверьте, что процессы
`TunnelClient.exe`/`TunnelServer.exe` завершены (Диспетчер задач), затем удаляйте
каталог. Если файл всё ещё занят — проверьте `HKCR\CLSID\{8F3C7A10-…}\LocalServer32`
(32-битное представление: `HKCR\WOW6432Node\CLSID\…`) и запущенные COM-клиенты.

## Кириллица и транслитерация

**Симптом:** Имена тегов с кириллицей отображаются искажённо (кракозябры или транслитерация).

**Причина и исправление:**
1. Протокол туннеля использует UTF-8 с 32-битным префиксом длины — кириллица
   передаётся корректно. В v1.1.5 серверные строки, `.ini` и `ItemID`
   нормализуются в UTF-8 (`NormalizeServerUtf8`), а `TunnelClient` применяет
   `NormalizeIncomingUtf8` и `Utf8ToWideStrict` к смешанным UTF-8/CP1251
   строкам; ветки `Zond`/`Зонд` и `Valves.*` проверены в MatrikonOPC Explorer.
2. Проблема может быть на стороне OPC-клиента (MatrikonOPC Explorer и др.),
   если он не поддерживает Unicode/UTF-8 для имён тегов. Попробуйте другое
   клиентское приложение или проверьте настройки кодовой страницы клиента.
3. Убедитесь, что `client.ini` и `server.ini` сохранены без BOM в UTF-8 (или
   CP1251 — сервер нормализует содержимое), а `TunnelClient.log`/
   `TunnelServer.log` открываются в редакторе с поддержкой UTF-8.

## Обрыв связи и качество COMM_FAILURE

**Симптом:** Теги показывают качество `OPC_QUALITY_COMM_FAILURE` (0x18).

**Нормальное поведение:** пока нет TCP-связи между `TunnelClient` и `TunnelServer`, все теги имеют качество `COMM_FAILURE`. После восстановления связи клиент заново получает список тегов и подписку — качество восстанавливается.

## `Browsed … leaves=249661` и `Failed to send browse response`

**Симптом:** сервер ~26 секунд обходит дерево, пишет
`leaves=249661, duplicate ItemIDs=233624`, затем `Failed to send browse response`,
клиент отключается.

**Исправлено в v1.1.3.** Zond2006 отдаёт из каждого узла почти всю таблицу
листьев. Теперь:
- повторы имён внутри узла отбрасываются **до** `GetItemID`;
- если узел не дал ни одного нового тега, его поддерево не обходится;
- плоский обход идёт первым, иерархия только дополняет;
- иерархический обход ограничен 200 000 имён.

Ожидаемый лог на Zond:

```
Browsed 16037 tags in ~2000 ms (flat=8189, hierarchy added=7848, names=23885,
        duplicate names=109872, branches=2, ...)
Sending browse response: 16037 tags, ~1000000 bytes
```

Если `Failed to send` остался, в строке `send frame type=3 failed:` будет
`WSA`-код и размер кадра. `10054` — клиент уже закрыл соединение, смотрите
`TunnelClient.log` (`recv frame failed`, `Disconnected`).

## «Таймаут ожидания MSG_BROWSE_RESP» в `TunnelSetup.exe`

**Симптом:** при нажатии «Просмотр тегов» через 8 секунд появляется
`Таймаут ожидания MSG_BROWSE_RESP.`, а в `TunnelServer.log` — ошибка отправки
кадра `MSG_BROWSE_RESP` (`10054`), хотя обход Zond2006 занимает 12–13 секунд.

**Исправлено в v1.1.4/v1.1.5.** `TunnelSetup.exe` ждёт ответ до 45 секунд и
пишет `TunnelSetup.log` рядом с `.exe` с общим чтением и `LogFlush()` до
отправки `MSG_BROWSE_REQ`, при таймауте и при закрытии сокета; лог доступен
даже если окно уже закрыло соединение. `TunnelServer.exe` дополнительно
кэширует результат Browse на `BrowseCacheTtlSec` (по умолчанию 600 с; `0`
отключает кэш): повторный просмотр в этом окне логируется как
`Browse cache hit` и не запускает повторный 12-секундный обход. В логе
отключения сервера поля `frames=` и `duration=` показывают, было ли
подключение коротким пустым probe (например, после кнопки «Проверить TCP»).
При обрыве/остановке `Browse` прерывается по `IsBrowseCancelled()` с логом
`Browse cancelled (generation=... sessionDead=... stop=...) after ... ms`.

## `AddItems` возвращает `0xC0040007` (`OPC_E_INVALIDITEMID`)

**Симптом:** в `TunnelServer.log` много строк
`AddItems failed for '1 шлз КТ2': 0xC0040007`, подписалась только часть тегов.

**Причина:** в v1.1.3 плоский обход при неудачном `GetItemID()` мог подставить
короткое имя листа вместо полного ItemID, а клиент использовал display-имя и
ItemID нераздельно.

**Исправлено в v1.1.4.** Сервер больше не отправляет короткие имена в
`AddItems`: принимается только канонический полный ItemID из `OPC_FLAT` или
`GetItemID()`, иначе имя пропускается со счётчиком `skipped`. Клиент получает
`itemId` и `browseName` раздельно (`MSG_BROWSE_RESP_ITEMS`) и передаёт в
подписку/`AddItems` исходный полный `itemId` без обрезки, сворачивания
пробелов и перекодировки. В логе сервера при ошибках теперь сводка по HRESULT и
первые 20 примеров с hex/UTF-8/ACP:

```
AddItems failed for 2 of 16037 tag(s); HRESULT summary: 0xC0040007 x2
AddItems failure[123]: hr=0xC0040007 itemId='...' hex='...' acp='...'
```

Если ошибка осталась, пришлите эти строки и `Browsed ...` из
`TunnelServer.log`.

## 7848 тегов — производительность

Туннель проверен на объёме 7848 тегов (Zond2006.OPCServer_1.1): подписка и чтение значений работают. При открытии окна выбора тегов 반복но проверяйте отсутствие утечек памяти/BSTR (см. раздел Known Issues в README).

## Куда смотреть логи

- `TunnelServer.log` — рядом с `TunnelServer.exe`
- `TunnelClient.log` — рядом с `TunnelClient.exe`
- `TunnelSetup.log` — рядом с `TunnelSetup.exe` (открывается до `WSAStartup`/COM и диалога)
- Уровень детализации: `LogLevel` (0=ERROR, 1=WARN, 2=INFO, 3=DEBUG) в соответствующем `.ini`.
- С v1.1.5 логи пишутся в **UTF-8 без BOM** с общим чтением (`FILE_SHARE_READ`),
  `FlushFileBuffers` на ключевых событиях и ротацией старого файла в `.old`
  при старте (чтобы CP1251/BOM-строки не смешивались с UTF-8). Путь к `.ini` и
  `.log` всегда абсолютный от каталога `.exe`. Короткая проверка TCP в
  `TunnelSetup.log` помечена `role=probe`, основной канал `TunnelClient.log` —
  `role=session`. Старые просмотрщики Windows XP могут показывать UTF-8
  кириллицу как «кракозябры» — открывайте лог в UTF-8-редакторе.
- Для проверки дерева ищите в `TunnelClient.log` строки `Browse response received: ... format=tree`, `Tag tree: registered ...`, `Tag tree paths: explicit from remote browse=...` и `Tag mapping[...]` (`handle`, `display`, `fullItemId`, `tagId`); в `TunnelServer.log` — `Sending browse response: ... format=tree`, `Browsed ... tree paths=...`, `AddItems pErrors: 0 of ... failed`, `SetActiveState pErrors: 0 of ... failed`, `Subscribe request/completed`, `Excluded ItemID cache rebuilt`.
- Если тег в SCADA остаётся `Bad, non-specific` без значения, ищите `Sending subscribe request`, `Subscribe ACK from server: requested=... added=... success=yes`, затем `Data change: ... mapped=... missed=0` и `Quality transition: ... 0xFFFF->0x00C0`.
- При обрыве/остановке ищите `recv frame failed ...; session marked dead`, `send frame ... failed: socket error=10053/10054 ...; marking session dead`, `Subscribe cancelled before/after ...`, `Subscribe aborted during ...`, `Browse cancelled ...`, `Shutdown requested: skipping RemoveItems`, `Shutdown waiting: thread=main COM op=... batch=[..] busy=... ms`, `TunnelClient cleanup complete`, `TunnelServer stopped`. Учтите: `generation` в `Subscribe request`/ACK (subscription generation) и в `AddItems`/`SetActiveState` (connection generation) — разные счётчики.
