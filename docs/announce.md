# Анонс релиза opcda-tunnel v1.1.4

## Короткий пост на русском (для форумов АСУ ТП / Telegram-чатов)

opcda-tunnel v1.1.4 — бесплатный OPC DA 2.0 туннель поверх TCP без DCOM, совместимый с Windows 2000 SP4 x86.

Если ваш OPC DA сервер за NAT/брандмауэром и DCOM не проходит — этот туннель пробрасывает OPC DA через обычный TCP. TunnelServer ставится рядом с OPC-сервером, TunnelClient — рядом со SCADA и выглядит для неё как локальный OPC DA сервер.

Что в v1.1.4:
- Канонические ItemID для Zond2006: короткие имена листьев больше не попадают в AddItems (устранён источник 0xC0040007 / OPC_E_INVALIDITEMID), кириллица, пробелы и `/` в именах веток сохраняются без изменений.
- Раздельные itemId и browseName в структурированном ответе просмотра, совместимость со старым протоколом сохранена.
- В client.ini по умолчанию BranchSep=. для Zond2006; дубликаты представлений сортировки схлопываются по полному ItemID.
- Диагностика AddItems: сводка по HRESULT и первые 20 проблемных ItemID в UTF-8/hex/ACP.
- Ранний лог с FILE_SHARE_READ/flush от каталога .exe до LoadConfig/LightOPC/COM; MSG_SUBSCRIBE_ACK и исправленный порядок callback подписки (синхронные начальные обновления LightOPC больше не теряются); диагностика сокетов, поколений, mapping и переходов качества.
- LightOPC: геометрический рост списков вместо +4 слота, меньше realloc при просмотре.
- PE подсистема 5.00 (Windows 2000), проверка импортов check_w2k_compat.py — пройдена.
- Офлайн-тесты: 16037 тегов (8189 flat + 7848 hierarchy), структурированный кадр ~1,1 МБ, протокол (включая ACK и legacy browse) и mock Zond2006 — пройдены; бинарники собраны MinGW-w64 win32-thread, C++98. Проверка на живом стенде Zond2006/MatrikonOPC Explorer — ожидается.

Источник: https://github.com/fwtbt-dead/opcda-tunnel

⚠️ Дисклеймер: предназначено для тестового контура и легаси-систем. Трафик не шифруется — используйте только в доверенной сети (или через VPN). Перед использованием в производстве проверьте лицензию (LightOPC — LGPL, OPC Foundation заголовки — все права защищены).

---

## Short announcement in English (for Reddit / Hacker News / OPC threads)

opcda-tunnel v1.1.4 — free OPC DA 2.0 tunnel over TCP, no DCOM, Windows 2000 SP4 x86 compatible.

If your OPC DA server is behind NAT/firewall and DCOM doesn't work, this tunnel forwards OPC DA over plain TCP. TunnelServer runs next to the OPC server, TunnelClient runs next to SCADA and appears as a local OPC DA server.

v1.1.4 changes:
- Canonical ItemIDs for Zond2006: short leaf names are never sent to AddItems (fixes 0xC0040007 / OPC_E_INVALIDITEMID); Cyrillic, multiple spaces and `/` inside branch names are preserved byte-for-byte.
- Separate itemId and browseName in a structured browse response, with legacy protocol compatibility.
- Shipped client.ini uses BranchSep=. for Zond2006; duplicate sort views are collapsed by canonical ItemID.
- AddItems diagnostics: HRESULT histogram plus first 20 failing ItemIDs in UTF-8/hex/ACP.
- Early shared-read logging with flushes from the .exe directory before LoadConfig/LightOPC/COM; MSG_SUBSCRIBE_ACK and fixed subscription callback ordering (synchronous initial LightOPC updates are no longer dropped); socket, generation, tag-mapping and quality-transition diagnostics.
- TunnelSetup browse wait raised to 45 s (Zond2006 browse takes 12-13 s), with early TunnelSetup.log flushes before MSG_BROWSE_REQ, on timeout and on socket close; TunnelServer caches Browse results for 30 s and logs connection frames/duration.
- New MSG_BROWSE_RESP_TREE carries explicit remote branch paths, preserving both Zond./Зонд. roots and sorting branches such as "Два бита / Краны"; AddItems/SetActiveState now log compact pErrors summaries, and probe/session roles are marked in logs.
- LightOPC list growth is geometric instead of +4 slots, reducing reallocations during browse.
- PE subsystem 5.00 (Windows 2000), W2K import compatibility check (check_w2k_compat.py) — passed.
- Offline tests passed: 16037 tags (8189 flat + 7848 hierarchy), ~1.1 MB structured frame, protocol (including ACK and legacy browse) and mock Zond2006; built with MinGW-w64 win32-thread, C++98. Live stand verification with Zond2006/MatrikonOPC Explorer is pending.

Source: https://github.com/fwtbt-dead/opcda-tunnel

⚠️ Disclaimer: intended for test circuits and legacy systems. Traffic is not encrypted — use only in trusted networks (or via VPN). Before production use, check licensing (LightOPC — LGPL, OPC Foundation headers — all rights reserved).
