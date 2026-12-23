# Сторонние компоненты и лицензионные уведомления (THIRD_PARTY NOTICES)

Проект **opcda-tunnel** состоит из собственного кода туннеля и ряда сторонних
компонентов. Ниже приведён перечень всех сторонних компонентов, их авторов,
статуса лицензии и местонахождения исходников в дереве репозитория.

## 1. LightOPC — библиотека сервера OPC DA (Lab43)

| Поле | Значение |
|------|----------|
| Компонент | LightOPC Server development library |
| Авторы | Timofei Bondarenko (2000–2002), Kostya Volovich (2000) |
| Исходники | `third_party/lightopc/` |
| Лицензия исходников | В заголовках файлов указан только copyright; проект исторически распространяется под **GNU LGPL v2.1** (см. `LICENSE`) |
| Статус в проекте | Статическая линковка в `TunnelClient.exe` и утилиты |
| Примечание | Код модифицирован (добавлена поддержка кириллицы, W2K-совместимая сборка, фикс `_crt_atexit`). Исходники модифицированных файлов остаются в `third_party/lightopc/` |

Файлы с копирайтом LightOPC (все в `third_party/lightopc/`):

- `advise_d.cpp`, `advise_q.cpp`, `anenum.cpp`, `browse.cpp`, `callback.cpp`,
- `cacheupd.c`, `charray.c`, `connpnt.cpp`, `connpnt.h`, `dopack.cpp`,
- `dllmain.c`, `enum.cpp`, `enum.h`, `enumgi.cpp`, `filter.cpp`,
- `geterr.c`, `growlist.c`, `growlist.h`, `groupman.cpp`, `hr_clock.c`,
- `iowrite.cpp`, `ioread.cpp`, `ioreal.cpp`, `ioasync.cpp`, `iniclr.c`,
- `itemman.cpp`, `itemprop.cpp`, `lic...` и другие — полный список см. в каталоге.
- Каждый файл содержит заголовок: `Copyright (c) ... by Timofei Bondarenko [, Kostya Volovich]`

## 2. unilog — универсальная утилита журналирования событий

| Поле | Значение |
|------|----------|
| Компонент | unilog (Universal EventLogging utility) |
| Авторы | Timofei Bondarenko (1996, 1999, 2000, 2001, 2002), Kostya Volovich (1996) |
| Исходники | `third_party/unilog/` |
| Лицензия исходников | В заголовках файлов указан только copyright; явно лицензия не dichiarée |
| Статус в проекте | Статическая линковка в `TunnelClient.exe` |
| Примечание | Файлы `condsb.c`, `lwsynch.c`, `rwlock.c` не компилируются отдельно — уже включены в `lightopc/losynch.c` |

Файлы с копирайтом unilog (все в `third_party/unilog/`):

- `advini.c`, `condsb.c`, `condsb.h`, `dllmain.c`, `lwsynch.c`, `lwsynch.h`,
- `logger.h`, `raserr.c`, `reglog.c`, `rwlock.c`, `rwlock.h`, `sockerr.c`,
- `ssperr.c`, `unilog.c`, `unilog.h`

## 3. OPC Foundation — заголовочные файлы OPC DA 2.0 / 3.0

| Поле | Значение |
|------|----------|
| Компонент | OPC-заголовки (`opcda.h`, `opccomn.h`, `opcerror.h`, `opccomn_i.c`, `opcda_i.c`) |
| Автор | The OPC Foundation (1997–2003) |
| Исходники | `third_party/opc/` |
| Лицензия | **Все права защищены (All Rights Reserved).** Предоставлены solely в рамках License Grant раздела спецификации OPC. Использование разрешено только для понимания и использования спецификаций OPC. |
| Статус в проекте | Собираются как часть туннеля (`IID`-символы) |
| Примечание | ⚠️ **Не является свободным/открытым ПО.** Требуется отдельное разрешение OPC Foundation на распространение бинарников, содержащих эти заголовочные файлы. Перед публикацией релиза уточните статус этих файлов у правообладателя. |

Файлы с копирайтом OPC Foundation:

- `third_party/opc/opcerror.h` — `(c) Copyright 1997-2003 The OPC Foundation`

## 4. Собственный код проекта (TunnelClient, TunnelServer, TunnelSetup, Common, скрипты)

| Поле | Значение |
|------|----------|
| Компонент | Код туннеля, протокол, скрипты сборки, CI |
| Исходники | `TunnelClient/`, `TunnelServer/`, `TunnelSetup/`, `Common/`, `scripts/`, корневой `Makefile` |
| Лицензия | **Не указано** — в файлах нет копирайтных заголовков и лицензионного уведомления |
| Примечание | ⚠️ Требуется добавить `LICENSE` и проставить копирайтные заголовки в файлы проекта перед публичным релизом. В настоящем релизе проектное кодирование暂но 고려ется как покрываемое `LICENSE` (LGPL v2.1) для компонентной модели, но это требует формального оформления 권리обладателем. |

## 5. Инструменты сборки

| Компонент | Статус |
|-----------|--------|
| MinGW-w64 i686 win32-thread (GCC 16.2.0) | Внешний инструментарий, не входит в репозиторий |
| Python 3.12 (скрипты `scripts/`) | Внешний инструментарий |
| GitHub Actions (`.github/workflows/build-win2k.yml`) | CI-конфигурация, часть проекта |

## Требования при распространении бинарников (статическая линковка)

1. **LightOPC (LGPL v2.1)** — при статической линковке в `TunnelClient.exe` вы должны:
   - предоставить полный исходный код LightOPC (включая ваши модификации) вместе с бинарником или по запросу на протяжении минимум 3 лет;
   - включить копию GNU LGPL v2.1 (`LICENSE`);
   - дать заметное уведомление о том, что библиотека используется и покрывается LGPL;
   - позволить пользователю модифицировать LightOPC и пересобирать исполняемый файл.

2. **OPC Foundation заголовки** — не являются свободными. Распространение бинарников, содержащих скомпилированные из этих заголовков символы, требует отдельного согласия OPC Foundation.

3. **unilog** — лицензия не dichiarée в исходниках. Рекомендуется связаться с авторами (Timofei Bondarenko) для уточнения условий распространения.

## Контактная информация

Авторы LightOPC / unilog: Timofei Bondarenko, Kostya Volovich (проект Lab43).
Официальный репозиторий туннеля: `https://github.com/fwtbt-dead/opcda-tunnel`
