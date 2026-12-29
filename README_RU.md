# nullarc-ng

**Драйверный стек AMD Radeon 780M для macOS Tahoe**

[English](README.md) | [Русский](README_RU.md)

Форк [nullarc](https://github.com/luuumi-dev/nullarc/tree/e1bbe9d0) для Radeon 780M. Оригинал уже запускал Metal через Mesa RADV и выводил рабочий стол на 120 Гц. Мы перенесли стек на **Lenovo IdeaPad Pro 5 83D3** (Ryzen 7 8845H, OLED 2880×1800 120 Гц, macOS Tahoe 26.7.1) и пошли дальше: рабочий стол целиком на GPU, динамический 10-битный scan-out включая `l10r`, копирование кадров GPU с проверкой латча дисплея, исправления стабильности Safari и хост-проверяемый каркас VCN.

В [дампах Lenovo 83D3](hardware/dumps/lenovo_83d3/) собраны таблицы ACPI, EDID панели, топология GPU и контрольные суммы прошивок.

## Релиз и установка одной командой

`nullarc-ng-780M-v0.1.0-alpha-x86_64.zip` — полный пакет для x86_64: `PhxBringup.kext`, `PhxAccel.kext`, собранный из `src/nmplugin` `NVMTLDriver.bundle`, Mesa RADV с патчами `0001`–`0009`, загрузчик Vulkan, ICD-манифест, `nvrm610.conf`, все девять прошивок GPU, скрипты запуска, `phxctl`/`mesboot`, образцы OpenCore и список обязательных кекстов, лицензии и установщик.

Нужны: macOS Tahoe 26, загружающаяся через OpenCore, Radeon 780M/760M/740M (PCI 1002:15bf/15c8/1900/164e) и уже работающие Lilu, VirtualSMC и AMFIPass. **Сначала сохраните копию папки EFI.**

```sh
unzip nullarc-ng-780M-v0.1.0-alpha-x86_64.zip
cd nullarc-ng
sudo ./install.sh --check   # необязательно: только проверки, ничего не меняет
sudo ./install.sh           # ставит EFI и систему; рабочий стол рисует 780M
```

Установщик монтирует EFI-раздел, копирует `PhxBringup.kext`, правит `config.plist` (Kernel → Add, нужные boot-args, `csr-active-config 7F080000`, `SecureBootModel Disabled`) с полным бэкапом, ставит прошивки GPU и скрипты запуска, собирает `PhxAccel.kext` в Auxiliary kernel collection, ставит плагин Metal и RADV и взводит `nvram phxfb-boot=1` для WindowServer.

**Перед перезагрузкой включите автоматический вход** (Системные настройки → Пользователи и группы): окно входа на GPU может оказаться чёрным. Если macOS попросит разрешить кекс, откройте Системные настройки → Конфиденциальность и безопасность, разрешите и перезагрузитесь ещё раз. Проверьте, что `/var/log/phxboot.log` заканчивается `done`, а `sysctl debug.phxfb_published debug.phxfb_latched` растут, пока меняется картинка. На пути GPU-копирования `debug.nvaccel_iop_ok` может стоять на месте.

`--apps-only` оставляет WindowServer на фреймбуфере прошивки (Metal только в приложениях); `--no-efi` не трогает OpenCore; `--efi-esp diskXs1` выбирает EFI с OpenCore, если EFI-разделов с OpenCore несколько. Подробно: [English](docs/INSTALL.md) · [Русский](docs/INSTALL_RU.md). Удаление: `sudo ./uninstall.sh`.

> `amfi=0x80` отключает проверку библиотек во всей системе: видео с FairPlay (Apple TV+, Netflix в Safari) перестаёт работать, а некоторые приложения могут не запуститься. В пакет не входят Lilu, VirtualSMC и AMFIPass. Системный сон / S4-гибернация и аппаратное декодирование VCN пока не работают.

## Что изменилось с e1bbe9d0

В `src/` добавлено **27 файлов** и изменено **22 из 140** исходных файлов. Сравнение по содержимому Git, без собранного плагина.

| Область | Вклад nullarc-ng |
|---|---|
| Вывод кадра | [CP DMA](src/nmplugin/nvmtl_cpdma.c) копирует кадр в один из двух буферов. Драйвер проверяет, что контроллер дисплея закончил переключение, прежде чем отдать буфер на повторную запись. |
| Цвет | [PhxAMDFB](src/phxaccel/accel/phxfb.cpp) меняет формат вместе с адресом кадра. При переходе BGRA → l10r GPU сохраняет 10 бит на канал. |
| Safari | Исправлены преждевременное освобождение памяти и пересечение идентификаторов буферов. Подробнее в [отчёте аудита](docs/AUDIT_FIXES_20261217.md). |
| Mesa | К семи исходным патчам добавлены 0008 и 0009 для повторного использования GPU-адресов и обработки ошибок загрузки данных. |
| Видео | Добавлены [модель VCN](src/phxbringup/PhxVcnEngine.h) и vcnprobe. Аппаратное декодирование пока не подтверждено. |
| Проверки | Число файлов в tests/ выросло с 36 до 62. |

Оригинал сообщает 116–120 FPS на Firebat U6C при 2560×1600. На Lenovo получили 119,1 FPS в тесте прокрутки. Машины и нагрузки разные, поэтому эти замеры не дают процента ускорения.

## Чего мы добились

- **Рабочий стол 780M на 120 Гц.** WindowServer композитит на GPU. Стресс-страница скролла на 260 CoreAnimation-карточек: **119,1 к/с из 120** (среднее 8,40 мс, p95 10 мс, p99 11 мс, максимум 19 мс).
- **Динамический выбор 10-битного формата scan-out, включая `l10r`.** Плагин передаёт формат поверхности вместе с флипом (`0x102`); `PhxAMDFB` программирует HUBP `DCSURF_SURFACE_CONFIG` (`b + 0x05e5`) в том же флипе, что и адрес: BGRA → ARGB8888 (`0x08`), l10r → ARGB2101010 (`0x0A`). CPU-фолбэк по-прежнему сужает в 8 бит и объявляет `0x08`. После фикса живой прогон GPU-копии подтвердил ~60 копий/с, среднее 1,27–1,30 мс, `flips_err 0` и рост `phxfb_latched`; живое переключение поверхности на `l10r` (HUBP `0x0A`) в том прогоне не наблюдалось и ещё требует подтверждения.
- **Вывод кадров через GPU.** Двухбуферный carve-out, записываемый сырыми **PM4 DMA_DATA** через `nvmtl_cpdma.c`: сверка ID поверхности с display pipe, ожидание латча, самопроверка DMA-окон, heartbeat/дедлайн-рукопожатие и автоматический откат на CPU-путь. Измерено **~1,3 мс** на кадр 2880×1800 (20,7 МБ), `flips_err 0`.
- **Закрыты все 28 пунктов 780M-Audit** (8 Metal, 7 memory, 6 display, 6 power, 1 video): исчерпание visible VRAM, чёрные плитки WebKit/Safari (`pendingUnmaps`, `doBoFree` Busy, коллизия memory type scan-out и BO-handle), зависание на 10-битном `l10r`, park/reuse `VkImage` (64 слота / 64 МиБ), дружественный планировщику сон, время жизни BO/VA, отложенные free, upload и резерв timeline, падения инициализации command buffer.
- **Правки Mesa готовы к upstream.** Патчи `0001`–`0009` в `mesa-patches-phoenix/`; общие Darwin/RADV-фиксы вынесены в чистую ветку для PR `pr/darwin-radv-lifetime-fixes` (время жизни BO и EBUSY-free, переиспользование VA, транзакционные uploads, безопасное создание command buffer, честные VCN caps).
- **Хост-проверяемый каркас VCN 4.x V2–V5.** Версионированный видео-ABI (селекторы 40–43), профили/планы прошивок с проверкой SHA-256 и непересекающимся размещением памяти, асинхронная машина состояний с 64-битными fence, проверка NV12/P010, семантика `SessionQueue` и `tools/vcnprobe`. Аппаратный VCN честно **не заявлен**: caps остаются нулевыми, пока не пройдёт реальная самопроверка.
- **Проверки.** `make -B test-offline`: **PASS** — **115 Python-тестов в 23 наборах, 23 C++ тестовых бинаря, 225 строк матрицы profile/mode/scenario**. `python3 tools/phxctl/verify_audit_fixes.py`: **ALL PASS**.

## Что ещё впереди

- Аппаратный bring-up VCN и реальные H.264 decode/encode, затем RADV video и MediaExtension.
- Системный сон / S4-гибернация (сон и пробуждение дисплея работают; полный системный сон не решён — паника DarkWake-watchdog остаётся).
- Прямой zero-copy scan-out, HDR/EDR, переменная частота обновления, внешние дисплеи и проверка стека не только на эталонном 83D3.
- Upstream правок Mesa/Darwin и изменений драйвера туда, где их примут.

## Проверка и сборка из исходников

```sh
make -B test-offline
# Дополнительный аудит требует дерева Mesa с патчами Phoenix в ../mesa-phoenix
python3 tools/phxctl/verify_audit_fixes.py

(cd src/phxaccel && sh build.sh /path/to/MacKernelSDK)
(cd src/phxbringup && sh build.sh /path/to/MacKernelSDK)
```

Текущий статус и план: [GOAL.md](GOAL.md). Аудит: [docs/AUDIT_FIXES_20261217.md](docs/AUDIT_FIXES_20261217.md). Установка: [docs/INSTALL.md](docs/INSTALL.md) · [docs/INSTALL_RU.md](docs/INSTALL_RU.md).

## Благодарности

Основано на [nullarc](https://github.com/luuumi-dev/nullarc) от luuumi-dev и контрибьюторов. Оригинальные условия лицензии — в `LICENSE`; см. также `THIRD_PARTY_NOTICES.md` и `LICENSES/`.
