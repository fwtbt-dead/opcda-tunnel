# Анонс релиза opcda-tunnel v1.1.5

## Короткий пост на русском (для форумов АСУ ТП / Telegram-чатов)

opcda-tunnel v1.1.5 — бесплатный OPC DA 2.0 туннель поверх TCP без DCOM,
совместимый с Windows 2000 SP4 x86 и Windows XP SP3 x86 (PE32/i386,
подсистема 5.00).

Если ваш OPC DA сервер за NAT/брандмауэром и DCOM не проходит — туннель
пробрасывает OPC DA через обычный TCP. `TunnelServer.exe` ставится рядом с
OPC-сервером (`Zond2006.OPCServer_1.1`), `TunnelClient.exe` — рядом со SCADA
и выглядит для неё как локальный OPC DA сервер (`LightOPC`).

Что в v1.1.5:
- Исправлен `0xC0040008` в `TunnelClient`: начальный `VARTYPE=VT_R8` вместо
  `VT_EMPTY`/`loTF_EMPTY`, теги добавляются до прихода первого обновления.
- Потоковая нормализация смешанных Latin/Cyrillic `ItemID`
  (`NormalizeIncomingUtf8`, `Utf8ToWideStrict`), hex-диагностика `Valves.*`.
- Единая UTF-8-нормализация конфигов, строк и ветвления на сервере; логи
  `TunnelServer`/`TunnelClient` — UTF-8 без BOM с ротацией старого лога в
  `.old`. Ветки `Zond`/`Зонд`, `Valves.*` и `excludeBranches` подтверждены в
  MatrikonOPC Explorer.
- Немедленная отмена `AddItems`/`SetActiveState`/`Browse`/`DATA_CHANGE` при
  `10053`/`10054`, смене `generation` или остановке службы; старое поколение
  больше не блокирует новое подключение и `BROWSE_REQ`/`BROWSE_RESP_TREE`.
- Остановка службы без `1053`: `g_stopEvent`, `shutdown` сокетов,
  `SERVICE_STOP_PENDING` с `dwWaitHint`/`dwCheckPoint` и
  `ServiceStopWatchdog`, который логирует COM-операцию и батч, задерживающие
  остановку.

Профиль стенда Zond2006.OPCServer_1.1 + LightOPC: 15 696 тегов (по 7 848 под
корнями `Zond` и `Зонд`), `DATA_CHANGE` quality `0x00C0`; сборка
MinGW-w64 i686 win32-thread, C++98; `check_w2k_compat.py` — `RESULT: OK`
(PE32, подсистема 5.00).

Установка/обновление: `TunnelServer.exe --install` (служба
`OpcDaTunnelServer`), `TunnelClient.exe --install` +
`TunnelClient.exe --regserver` (служба `OpcDaTunnelClient`); `TunnelSetup.exe`
— настройка, проверка TCP/просмотр тегов и управление службами. Перед
обновлением снимите старые службы (`--uninstall`, `--unregserver`) из старого
каталога.

Источник: https://github.com/fwtbt-dead/opcda-tunnel

⚠️ Дисклеймер: предназначено для тестового контура и легаси-систем. Трафик не
шифруется — используйте только в доверенной сети (или через VPN). Перед
использованием в производстве проверьте лицензию (LightOPC — LGPL, OPC
Foundation заголовки — все права защищены).

---

## Short announcement in English (for Reddit / Hacker News / OPC threads)

opcda-tunnel v1.1.5 — free OPC DA 2.0 tunnel over TCP, no DCOM, compatible with
Windows 2000 SP4 x86 and Windows XP SP3 x86 (PE32/i386, subsystem 5.00).

If your OPC DA server is behind NAT/firewall and DCOM doesn't work, this tunnel
forwards OPC DA over plain TCP. TunnelServer runs next to the OPC server
(`Zond2006.OPCServer_1.1`), TunnelClient runs next to SCADA and appears as a
local OPC DA server (LightOPC).

v1.1.5 changes:
- Fixed `0xC0040008` in TunnelClient: initial `VARTYPE=VT_R8` instead of
  `VT_EMPTY`/`loTF_EMPTY`, so tags are accepted before the first update.
- Streaming mixed Latin/Cyrillic ItemID normalization
  (`NormalizeIncomingUtf8`, `Utf8ToWideStrict`) with hex diagnostics for
  `Valves.*`.
- Unified UTF-8 normalization for server configs, strings and branching;
  TunnelServer/TunnelClient logs are UTF-8 without BOM and rotate the previous
  log to `.old`. `Zond`/`Зонд` roots, `Valves.*` and `excludeBranches` verified
  in MatrikonOPC Explorer.
- Immediate cancellation of `AddItems`/`SetActiveState`/`Browse`/`DATA_CHANGE`
  on `10053`/`10054`, generation change or service stop; stale generations no
  longer block new connections or `BROWSE_REQ`/`BROWSE_RESP_TREE`.
- Service stop without `1053`: `g_stopEvent`, socket `shutdown`,
  `SERVICE_STOP_PENDING` with `dwWaitHint`/`dwCheckPoint`, and
  `ServiceStopWatchdog` logging the COM operation/batch that delays shutdown.

Zond2006.OPCServer_1.1 + LightOPC test profile: 15,696 tags (7,848 under each
of `Zond` and `Зонд`), `DATA_CHANGE` quality `0x00C0`; built with MinGW-w64
i686 win32-thread, C++98; `check_w2k_compat.py` — `RESULT: OK` (PE32 subsystem
5.00).

Install/upgrade: `TunnelServer.exe --install` (service `OpcDaTunnelServer`),
`TunnelClient.exe --install` + `TunnelClient.exe --regserver` (service
`OpcDaTunnelClient`); `TunnelSetup.exe` configures INI, checks TCP / browses
tags and manages services. Uninstall old services (`--uninstall`,
`--unregserver`) from the old directory before upgrading.

Source: https://github.com/fwtbt-dead/opcda-tunnel

⚠️ Disclaimer: intended for test circuits and legacy systems. Traffic is not
encrypted — use only in trusted networks (or via VPN). Before production use,
check licensing (LightOPC — LGPL, OPC Foundation headers — all rights reserved).
