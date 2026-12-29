# Goal: nullarc-ng — автономный графический стек AMD RDNA3 для Darwin

> Актуально на **29 декабря 2026**. Референсная машина — Lenovo IdeaPad Pro 5 83D3
> (Ryzen 7 8845H, Radeon 780M, OLED 2880×1800 120 Гц, macOS Tahoe 26.7.1).
> Стабильная точка драйвера: тег `stable-2026-12-18`, коммит `ce84aa5`.

## Цель проекта

Довести графический стек AMD Radeon 780M на Darwin (x86_64, macOS Tahoe 26) до состояния
полноценного драйвера, а не экспериментального демо:

- **Рабочий ускоренный стол и Metal/RADV** на 780M с плавным выводом на OLED-панель,
  включая 10-битный вывод (`l10r`) без потери цвета и без зависаний.
- **Собственный предсказуемый путь кадра** — от Metal/RADV до HUBP: GPU-копирование,
  проверка латча флипа, безопасное переиспользование буферов и автоматический откат.
- **Стабильность и восстановление**: никаких «чёрных плиток», утечек BO/VA и зависаний
  композитора; при сбое — безопасный возврат на фреймбуфер прошивки без потери доступа
  к системе.
- **Видео VCN 4.x** с настоящим аппаратным self-test и только после него — RADV video и
  MediaExtension; до этого честные нулевые caps и `Unsupported`.
- **Открытость и повторяемость**: патчи Mesa, пригодные для upstream, офлайн-тесты,
  воспроизводимая сборка и релизный пакет с установкой в одну команду.

Все аппаратные утверждения должны быть подтверждены на 83D3 или прямо помечены как
непроверенные. Офлайн-модели — это контракты и проверки логики, а не доказательство работы
на железе.

## Что уже достигнуто

### 1. Запуск GPU и загрузка

- [x] `PhxBringup.kext` загружает прошивки GPU через PSP, поднимает GFX/MES и GPUVM
      на 83D3; сборка закреплена в `stable-2026-12-18`.
- [x] `PhxAccel.kext` собирается в Auxiliary kernel collection; `PhxAMDFB` забирает
      панель, `PhxAGDC` управляет армом и удержанием панели на время запуска.
- [x] `phxboot.sh` автоматически поднимает GPU и Metal-ускоритель при загрузке,
      удерживает панель до готовности, выбирает профиль и список приложений.
- [x] Защита от циклов: маркер `/var/db/phxboot.pending` для незавершённой загрузки,
      kill switch `/Users/Shared/gpu/phxboot-off`, one-shot `nvram phxfb-boot=1`
      только после здоровой загрузки M2, возврат WindowServer на фреймбуфер прошивки
      после серии падений/зависаний, отключение фоновых нейросетей на GPU.
- [x] Профили и режимы: `full-accel`, `display-only`, `bringup-diagnostic`,
      `recovery-framebuffer`, `off`; режимы `auto`/`gpu-copy`/`cpu-fallback`/`diagnostic`.
- [x] `phxctl`, `mesboot`, `phxwatch`, `phxclaimwatch`, `rungpu.sh`, диагностика и
      recovery-инвентарь 83D3; дампы ACPI/EDID/PCI/GPU сохранены в
      `hardware/dumps/lenovo_83d3/`.

### 2. Дисплей и вывод кадра

- [x] Рабочий стол WindowServer композитится на 780M на 120 Гц; стресс-страница
      CoreAnimation (260 карточек) дала **119.1 fps из 120** (среднее 8.40 мс, p95 10 мс,
      p99 11 мс, максимум 19 мс; VBL 118–121/с, CPDMA 115–127 копий/с).
- [x] Двухбуферный carve-out в display arena: кадры копируются на GPU сырыми
      **PM4 DMA_DATA** через `nvmtl_cpdma.c`, без RADV-сабмитов на пути кадра.
      В живом прогоне: ~60 копий/с, среднее **1.27–1.30 мс** на кадр 2880×1800
      (20.7 МБ), `flips_err 0`, `phxfb_published` и `phxfb_latched` растут (`nvaccel_iop_ok` на GPU-пути может стоять).
- [x] Сверка ID поверхности с display pipe, кэш импорта исходных страниц, ожидание
      латча флипа, самопроверка DMA-окон, heartbeat/deadline-рукопожатие и
      автоматический откат на CPU-путь при ошибке.
- [x] **Динамический формат HUBP**: формат поверхности передаётся в флип (`0x102`),
      `PhxAMDFB` пишет `HUBPREQ0_DCSURF_SURFACE_CONFIG` (`b + 0x05e5`) в том же
      флипе, что и адрес: BGRA → ARGB8888 (`0x08`), `l10r` → ARGB2101010 (`0x0A`).
      CPU-фолбэк по-прежнему сужает 10→8 бит и явно объявляет `0x08`.
      *Статус проверки:* путь GPU-копии после деплоя проверен вживую; переключение
      поверхности на `l10r` (HUBP `0x0A`) в том прогоне не наблюдалось — отдельная
      живая проверка `0x0A` остаётся подтвердить.
- [x] Курсор, 120 Гц OTG, проверка панели/EDID, `display-only` режим и отладочные
      sysctl (`phxfb_hubp`, `phxfb_vbl_n`, `phxfb_published`, `phxfb_latched` и др.).
- [ ] Внешние дисплеи, DP-линк-тренинг, HDR/EDR, переменная частота обновления.
- [ ] Прямой zero-copy scan-out (сейчас GPU-копия в carve-out; `direct-scanout` честно
      откатывается на CPU-путь).

### 3. Metal, RADV и плагин

- [x] `NVMTLDriver.bundle` + Mesa RADV работают под Metal 3; Safari/RUTUBE,
      Metal compute/render/reuse и Vulkan-`vkprobe` проходят на 83D3.
- [x] **780M-Audit закрыт полностью — 28 из 28** (8 Metal, 7 memory, 6 display,
      6 power, 1 video). Ключевые исправления:
  - visible VRAM: `NO_CPU_ACCESS`-аллокации уходят сначала в hi-пул, видимый
    256 МиБ остаётся под CPU-mappable буферы и дескрипторы; `phxb_vis_refused`
    подтверждено 0 вживую (до фикса 974, OOM `vkCreateDescriptorPool`).
  - чёрные плитки WebKit/Safari: гейт `pendingUnmaps` в `doGemVa`, отложенный
    `doBoFree` не отдаёт `Success` при живых mapping, memory type scan-out
    выше `0x1000` (нет коллизии с BO-handle 1..4095).
  - 10-битный путь: сырая GPU-копия без сужения, динамический формат HUBP.
  - `VkImage` park/reuse (64 слота / 64 МиБ), снижение чехарды текстур.
  - busy-spin ожидания заменены на `IOLockSleepDeadline`/`IOSleep`, меньше CPU.
  - время жизни BO/VA, отложенные free при EBUSY, порядок снятия handle,
    повтор временных ошибок MAP, альтернативный VA, резерв timeline-сигналов,
    транзакционные upload и безопасное создание command buffer.
- [x] `NVMTLDriver` пересобран из `src/nmplugin`; исходники в `nullarc-ng`
      совпадают со стабильной точкой.
- [ ] Остаточный упор живого скролла тяжёлого rutube в CPU (WebContent ~135%,
      WindowServer ~97%, WebKit.GPU ~69%): панель получает ~75–85 обновлений/с
      при VBL 120/с и копии 1.4 мс. Это не узкое место вывода кадра, но следующий
      резерв производительности.

### 4. Mesa / RADV

- [x] Патчи `0001`–`0009` в `mesa-patches-phoenix/` (включая 0008 — повторное
      использование GPU-адресов и 0009 — обработка ошибок upload).
- [x] Общие исправления Darwin/RADV вынесены в чистую ветку для PR
      `pr/darwin-radv-lifetime-fixes` в `mesa-phoenix` (коммиты `bfb8ba5cec3`,
      `eaf730127fd`): BO lifetime/EBUSY, порядок снятия handle, retry MAP, альтернативный
      VA, резерв timeline, транзакционные upload, failure-safe command buffer,
      честные VCN caps/ring/firmware.
- [x] `libvulkan_radeon.dylib` собран из ветки PR (20 247 880 байт, sha256
      `e799fe95…`), подписывается ad-hoc и входит в релизный пакет.
- [ ] Отправить ветку PR в upstream Mesa и провести ревью.

### 5. VCN 4.x

- [x] Версионированный видео-ABI (`src/phxvideo/PhxVideoABI.h`, селекторы 40–43).
- [x] `PhxVcnProfile`, `PhxVcnFirmwarePlan`, `PhxVcnEnginePlan`: точное
      соответствие версий, проверка заголовков и SHA-256 прошивок, непересекающееся
      размещение относительно TMR/framebuffer/rings.
- [x] `phx::vcn::Engine` с held-memory при ошибке и 64-битным `FenceExtender`;
      проверка NV12/P010, порядок пакетов, семантика `SessionQueue`
      (один терминальный результат, drain/reset/reconfigure).
- [x] `tools/vcnprobe` и `tests/test_phx_vcn.cpp`; V2–V5 закрыты в реестре аудита.
- [ ] **Аппаратный bring-up VCN**: MMHUB0, загрузка firmware через PSP, старт и
      self-test, реальные IB/декодирование/кодирование. До этого caps остаются
      нулевыми, `PHXN_INFO_VIDEO` не выставлен, селекторы возвращают Unsupported.
- [ ] RADV video и MediaExtension appex после успешного self-test.

### 6. Восстановление, офлайн-модели и архитектура

- [x] Host-модели lifecycle PhxCore, выбора режима, PhxPresent lease/fence/latch,
      DCN power/vblank/refresh, frontend prepare/publish/rollback, fault-injection
      матрица `profile × mode × scenario` и device-reset recovery.
- [x] Явный контракт `PhxHardwareOps` и Native-binding для MMIO/memory/VM/queue/fence/
      vblank/firmware; read-only PT0 walker; классификация hang snapshots; VRAM registry.
- [x] Меры против зависаний surface-write: fail-closed трекер, read lease, сериализация
      flip/submit, удержание текущей и предыдущей поверхности до принятого flip.
- [x] Recovery-инвентарь 83D3 и R1 IONDRV adapter notes (офлайн-контракты; реальный
      Recovery KC и аппаратный Recovery R1–R3 ещё не подтверждены).

### 7. Проверки, стабильная точка и релиз

- [x] `make -B test-offline`: **PASS** — **115 Python-тестов в 23 наборах,
      23 C++ тестовых бинаря, 225 строк матрицы profile/mode/scenario**.
- [x] `python3 tools/phxctl/verify_audit_fixes.py`: **ALL PASS**.
- [x] Стабильная точка `ce84aa5`, тег `stable-2026-12-18` (61 файл, +4657/−429).
- [x] Репозиторий `nullarc-ng` создан как форк `luuumi-dev/nullarc@e1bbe9d0`;
      в нём исходники, дампы Lenovo 83D3, лицензии и этот GOAL.
- [x] Готов полный релизный пакет `nullarc-ng-780M-v0.1.0-alpha-x86_64.zip`: два кекса,
      `NVMTLDriver.bundle` (наш плагин + upstream air-runtime/translate),
      подписанная наша RADV, Vulkan loader, ICD, `nvrm610.conf`, 9 прошивок,
      скрипты, `phxctl`/`mesboot`, образцы OpenCore, лицензии и установщик.
- [x] Установка в одну команду: `install.sh` находит все EFI-разделы с OpenCore
      (отдельный диск с OpenCore тоже; при нескольких просит `--efi-esp diskXs1`),
      копирует `PhxBringup.kext`, патчит `config.plist` (Kernel→Add, boot-args,
      csr-active-config, SecureBootModel) с бэкапом, ставит систему/AuxKC/плагин/RADV,
      взводит `nvram phxfb-boot=1`; `uninstall.sh` убирает систему и запись в OpenCore
      с бэкапом, пересобирает AuxKC без потери сторонних кекстов и сохраняет
      `/Users/Shared/gpu/backup` и пользовательские файлы.

## Что требует подтверждения на железе

| Область | Статус |
|---|---|
| Desktop 120 Гц, GPU-копия, латч, Safari/RUTUBE без чёрных плиток | подтверждено на 83D3 |
| 10-битный HUBP `0x0A` при живой поверхности `l10r` | код готов и задеплоен; отдельное живое переключение `0x0A` не перепроверено после финальной сборки |
| VCN hardware decode/encode | только хост-каркас и модели; аппаратно не запущено |
| Системный сон / S4-гибернация | не работает; см. ниже |
| Recovery (IONDRV/PhxAMDFB в Recovery KC) | только офлайн-модели и инвентарь |
| Другие 780M/760M/740M машины | не проверялись; эталон — Lenovo 83D3 |

## Открытые задачи по приоритету

1. **Системный сон и S4-гибернация.** Сейчас после `pmset sleepnow` ноутбук
   не засыпает: DarkWake-таймаут 180 с и паника
   `Sleep transition timed out after 180 seconds while entering darkwake on way to sleep`,
   код `0xa9f9fa52 00000031`. HibernationFixup 1.5.4 и `hbfx-ahbm=129` проблему не решили;
   правки `PMinit`/`familyDidWake`/`fSysSlept`/`fWakeGate` в `PhxAMDFB` остаются WIP
   вне `nullarc-ng` и не проверены. Нужно найти причину зависания DarkWake (питание/
   USB/дисплей/AGDC/PCI PM) и довести сон/пробуждение до рабочего состояния.
2. **VCN 4.x hardware bring-up.** Начать с `docs/PHX_VIDEO_V2_V5.md`: MMHUB0, PSP
   load VCN firmware, кольца, self-test, затем реальный decode; только после этого
   поднимать caps и RADV video/MediaExtension.
3. **Живая проверка `l10r`.** Добиться переключения WindowServer на 10-битную
   поверхность `l10r`, убедиться в `HUBP surf_cfg = 0x0a` и отсутствии полос/зависаний;
   проверить переключения BGRA ↔ l10r в обе стороны.
4. **Производительность композитора.** Снизить CPU WindowServer/WebContent на тяжёлых
   страницах (остаточные `CA::Render`, `nvmtl_snapshot_set_md`, `radv_UpdateDescriptorSets`),
   чтобы приблизить живой скролл rutube к 120 Гц.
5. **Display/PhxPresent.** Прямой zero-copy scan-out там, где он безопасен, внешние
   дисплеи, DP link training, HDR/EDR, VRR; DC power states и яркость/подсветка.
6. **Upstream и география.** Отправить Mesa PR `pr/darwin-radv-lifetime-fixes`;
   проверить сборку/установку на других 780M/760M/740M и на чистой macOS Tahoe с
   OpenCore; проверить установщик на системе без уже одобренного kext.
7. **Recovery.** Довести R1–R3: собственный IONDRV adapter в Recovery, реальный
   GPU bring-up и кадр в Recovery; пока только кандидаты и офлайн-модели.

## Долгосрочная архитектура

Логически разделить стек на компоненты с явными контрактами (без обязательного
дробления на отдельные kext):

- **PhxCore** — единственный владелец аппаратного состояния: firmware, GMC/GART/GPUVM,
  VMID, GFX/MES/SDMA, очереди, память, watchdog, power, reset.
- **PhxDisplay** — backend DCN: панель/коннекторы, режимы, цвета, яркость, курсор,
  vblank, аппаратное подтверждение flip.
- **PhxPresent** — транзакции вывода, lease scanout-буферов, форматы/layout, fences,
  latch, поколения ресурсов, безопасный fallback.
- **PhxMetal** — существующая интеграция Metal/RADV; сохранить как основной путь.
- **Frontends** — текущий `PhxAMDFB`, затем IONDRV adapter/диагностический frontend
  и Recovery.

## Критерии следующей стабильной точки

- `make -B test-offline` — PASS (Python-наборы, C++-бинари, матрица profile/mode/scenario).
- `python3 tools/phxctl/verify_audit_fixes.py` — ALL PASS; `git diff --check` чист.
- На 83D3 после чистой перезагрузки: `/var/log/phxboot.log` заканчивается `done`,
  `phx-build` и `com.luuumi.PhxAccel` загружены, `debug.phxfb_latched` растёт,
  `flips_err 0`, `nvaccel_iop_fail 0`, `phx_hang_kills 0`.
- Пройдены Safari/RUTUBE-сценарии без чёрных плиток и OOM, проверено переключение
  `l10r` (HUBP `0x0a`) и обратно.
- Проверены сон/пробуждение (хотя бы дисплейный сон; системный сон — отдельный
  обязательный пункт перед «daily driver»).
- Релизный ZIP устанавливается на чистую систему одной командой, переживает
  обновление и удаляется `uninstall.sh` без ручной правки EFI.

## Быстрые ссылки

- Установка: `docs/INSTALL.md`, `docs/INSTALL_RU.md`; в релизном пакете — `INSTALL.md`/`INSTALL_RU.md`.
- Аудит и исправления: `docs/AUDIT_FIXES_20261217.md`, `docs/AUDIT-2026-11-14.md`.
- VCN: `docs/PHX_VIDEO_V2_V5.md`, `tools/vcnprobe`.
- Офлайн-тесты: `docs/OFFLINE_TESTING.md`, `Makefile` (`make -B test-offline`).
- Восстановление: `docs/recovery-83d3-20261217.md`, `tools/phxctl/rungpu.sh`.
- Железо 83D3: `hardware/dumps/lenovo_83d3/`.
- Сборка кексов: `src/phxaccel/build.sh`, `src/phxbringup/build.sh` (нужен MacKernelSDK).
