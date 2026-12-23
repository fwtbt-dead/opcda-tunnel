# Анонс релиза opcda-tunnel v1.1.3

## Короткий пост на русском (для форумов АСУ ТП / Telegram-чатов)

opcda-tunnel v1.1.3 — бесплатный OPC DA 2.0 туннель поверх TCP без DCOM, совместимый с Windows 2000 SP4 x86.

Если ваш OPC DA сервер за NAT/брандмауэром и DCOM не проходит — этот туннель пробрасывает OPC DA через обычный TCP. TunnelServer ставится рядом с OPC-сервером, TunnelClient — рядом с SCADA и выглядит для неё как локальный OPC DA сервер.

Что в v1.1.3:
- Фикс бесконечного цикла _crt_atexit/atexit (коммит 7a22c83) — больше нет зависания при выходе.
- PE подсистема 5.00 (Windows 2000), проверка импортов check_w2k_compat.py — пройдена.
- Проверено на 7848 тегах (Zond2006.OPCServer_1.1): подписка и чтение значений работают.
- Все три exe собраны MinGW-w64 win32-thread, C++98.

Источник: https://github.com/fwtbt-dead/opcda-tunnel

⚠️ Дисклеймер: предназначено для тестового контура и легаси-систем. Трафик не шифруется — используйте только в доверенной сети (или через VPN). Перед использованием в производстве проверьте лицензию (LightOPC — LGPL, OPC Foundation заголовки — все права защищены).

---

## Short announcement in English (for Reddit / Hacker News / OPC threads)

opcda-tunnel v1.1.3 — free OPC DA 2.0 tunnel over TCP, no DCOM, Windows 2000 SP4 x86 compatible.

If your OPC DA server is behind NAT/firewall and DCOM doesn't work, this tunnel forwards OPC DA over plain TCP. TunnelServer runs next to the OPC server, TunnelClient runs next to SCADA and appears as a local OPC DA server.

v1.1.3 changes:
- Fixed infinite _crt_atexit/atexit loop (commit 7a22c83) — no more hang on exit.
- PE subsystem 5.00 (Windows 2000), W2K import compatibility check (check_w2k_compat.py) — passed.
- Verified on 7848 tags (Zond2006.OPCServer_1.1): subscription and value reading work.
- Built with MinGW-w64 win32-thread, C++98.

Source: https://github.com/fwtbt-dead/opcda-tunnel

⚠️ Disclaimer: intended for test circuits and legacy systems. Traffic is not encrypted — use only in trusted networks (or via VPN). Before production use, check licensing (LightOPC — LGPL, OPC Foundation headers — all rights reserved).
