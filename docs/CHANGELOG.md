# CHANGELOG / Release Notes — opcda-tunnel v1.1.1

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
