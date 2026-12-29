# Goal: nullarc-x — автономный графический стек AMD RDNA3 для Darwin

## Цель проекта

Развить уже работающий Radeon 780M стек в полноценный драйвер для Darwin: аппаратная инициализация и управление GPU не должны зависеть от пользовательской macOS и `phxboot`; display backend должен иметь собственный lifecycle; существующие Metal/RADV и рабочий вывод на OLED нужно сохранить. Дальше — ранний framebuffer в штатном Recovery, согласованный present scheduler и прямой scanout там, где он действительно совместим.

Все этапы ниже входят в объём реализации: их нужно довести до кода, офлайн-моделей и проверок. Сейчас физического тестового стенда нет, поэтому аппаратные свойства нельзя помечать подтверждёнными; для всех доступных веток нужна проверяемая модель устройства.

## Статус офлайн-реализации в этой ветке

В код добавлены host-модели lifecycle PhxCore, выбора режима, PhxPresent lease/fence/latch, DCN modes/power/vblank/refresh policy, frontend prepare/publish/rollback и изолированных VCN/DMUB-команд. К ним подключена fault-injection матрица `profile × mode × scenario`, теперь включая device-reset recovery. Явный `PhxHardwareOps` контракт охватывает MMIO, память/VM, очередь/fence, vblank и firmware; host-тест выбирает `HostModel`, а native backend не появляется автоматически. Нативные `rreg/wreg`, memory allocate/release, offset-aware VM map/unmap, IB submit, per-queue fence wait, retired-read и vblank-read уже идут через явный `Native` ops binding (MMIO — через bounds-checked `PhxMmioWindow`); плюс firmware: драйвер сохраняет копию образа и отдаёт её через `firmwareLoad`; вне контракта остаётся только BAR0-запись в `fw_buf`. Read-only PT0 walker проверяет каждый 4-КиБ лист и требуемые `READ/EXEC`; диапазон диагностируется целиком до первой ошибки. VRAM registry теперь идемпотентен при повторном резервировании. Модель классифицирует валидные hang snapshots и требует полный набор доказательств до снятия quarantine после reset. Повторный аудит также добавил тестируемый fail-closed трекер незавершённых surface-write: timeout не снимает pending, переполнение таблицы замораживает present, CPU pageoff/present держат read lease, прямой flip сериализован с новым submit, а GPU-copy держит текущую и предыдущую поверхность до принятого flip. Если write mark встречает активный reader lease, command buffer получает ошибку до GPU submit вместо бесконечного ожидания. Host-transfer диапазоны проверяются общим C-хелпером на переполнение и выход за буфер; диагностические счётчики синхронизированы атомарно. `phxctl profile|mode` атомарно сохраняет загрузочный запрос; `phxboot` вычисляет политику следующего запуска; состав OpenCore/Recovery KC этим интерфейсом не меняется. Host-модели являются исполняемыми контрактами, а не доказательством доступности Apple ABI.

| Этап | Что реализовано и проверяется офлайн | Что требует железа/системной среды |
|---|---|---|
| Hang / PT / queue / VM | Read-only PT0 walker с проверкой READ/EXEC всех страниц IB, sequence/watchdog/TLB/VMID invariants, hang classification, reset-recovery proof, deferred BO retirement и host fault injection | Реальные PT0, E1→E8, PM4/PFP/RPTR, TLB invalidate и hang snapshots |
| PhxCore | Lifecycle/fault/recovery host-модель, fail-closed native пути, явный hardware-op контракт и native-адаптеры MMIO/memory/VM/queue/fence/vblank/firmware | Фактический порядок IP firmware, reset и успешный recovery на 780M |
| PhxDisplay / PhxPresent | EDID base/CTA DTD parse/checksum, bounded AUX ACK/NACK/DEFER/timeout transport, DPCD 1.0–1.4 receiver-cap parse, connector/primary-plane atomic model, modes, frontend rollback, leases/fences/latch, power/vblank, HDR/overlay gating и refresh hysteresis | Native DCN split, DPCD link training, eDP, цвета, sleep/wake и подтверждение scanout |
| Recovery frontends | Явные PhxAMDFB/IONDRV/AppleParavirt типы, ABI adapter и lifecycle-модель prepare/publish/rollback | Состав Recovery KC и реальный IONDRV/R1 ABI |
| Metal / copy / ownership | Существующие RADV пути, checked host-transfer range, CPU fallback и поверхностные leases до flip | GPU выполнение, цвета/latency и стабильность композитора |
| VCN / DMUB / расширения | Изолированные command/lifecycle модели с отказами и таймаутами | Настоящие firmware-команды, VideoToolbox, overlay, HDR/PSR и внешние дисплеи |
| Профили / modes / тесты | `phxctl`, manifest/hash/status/rollback, детерминированная матрица режимов | Загрузка выбранных kext-профилей и проверка переключений на 83D3 |

Полный набор запускается командой `make test-offline`; сценарии и ограничения описаны в [docs/OFFLINE_TESTING.md](docs/OFFLINE_TESTING.md), отчёт и полная матрица появляются в `build/`. Hardware-only пункты ниже остаются открытыми, пока не будет реального 83D3/Tahoe стенда.

## Архитектурная цель

Логически разделить стек на компоненты с явными контрактами. Это не требует заранее разбивать код на отдельные kext.

- **PhxCore** — единственный владелец аппаратного состояния: firmware, GMC/GART/GPUVM, VMID, GFX/MES/SDMA, очереди, память, watchdog, power и reset.
- **PhxDisplay** — backend DCN: панель и коннекторы, режимы, цвета, яркость, курсор, vblank и аппаратное подтверждение flip.
- **PhxPresent** — транзакции вывода, lease scanout-буферов, форматы и layout, fences, latch, поколения ресурсов и безопасный fallback.
- **PhxMetal** — существующая интеграция Metal/RADV и GPU rendering. Сохранить её как основной ускоренный путь.
- **Frontends** — сначала текущий `PhxAMDFB`, затем отдельно исследуемые IONDRV adapter и диагностический frontend.

## Дополнительная офлайн-реализация

- [x] PT0 walker остаётся read-only, ограничивает диапазон 256 страницами и проверяет `READ/EXEC` на каждом листе IB; host-тесты покрывают ступени PT, права, канонические VA и неполные диапазоны. Съём фактических PT0/IB регистров остаётся hardware-only.
- [x] Один монотонный sequence epoch используется mock и real queue; `lastProgress` запускается при adopt и первом submit после idle. Host-тесты проверяют сохранение старого epoch и оба старта таймера.
- [x] TLB timeout fail-closed запрещает новые GPU submit, а recovery-модели не снимают quarantine без drain, всех VMID invalidations, retry sequence/fence и framebuffer proof.
- [x] Добавлена классификация валидных hang snapshots: queue stall, active-wave stall, VM/TLB, firmware loss, display fault, device reset; неполный snapshot остаётся `Unknown`.
- [x] Device-reset модель проходит только после повторной готовности firmware/memory/engines/display, сохранения CPU framebuffer, invalidation всех VMID и завершившегося retry fence.
- [x] VRAM reservation registry обновляет точный повторный диапазон без дубликата, проверяет overflow и fail-closed при заполнении; wire layout свойства сохранён.
- [x] Политика частоты повышает до высокой при активности и снижает после idle delay/min dwell; modeset отклоняется без drain/display-idle/backend ack.
- [x] Bounded EDID parser проверяет header/checksum/version/declared block count, base и CTA detailed timings, отвергает некорректные режимы транзакционно и переносит физический размер/режимы в PhxDisplay caps.
- [x] Bounded AUX helper ограничивает адрес/длину/retry budget, повторяет только DEFER и коммитит read data в caller buffer только после ACK.
- [x] DPCD capability parser проверяет revision, legacy link-rate code, lane count, enhanced framing/TPS3/TPS4 и truncation; DP 2.x UHBR/link training остаются отдельным этапом.
- [x] `phxCommitMode` отвергает несогласованные requested/effective path планы до изменения generation.

## Текущая рабочая ветка: стабилизация и диагностика

Сначала закрыть непосредственную цепочку зависаний и получить воспроизводимую базовую стабильность. Большой рефакторинг не должен скрыть или смешать эти результаты.

### Открытая проверка PT0

- [x] По таблицам клиентских VMID вложенный IB отображён для всех нужных клиентов; `NOT-PRESENT` у vmid 13 относится к compute-клиенту, которому этот IB не нужен.
- [x] Fault-счётчики в наблюдавшемся зависании оставались нулевыми; отсутствия отображения в клиентской PT не найдено.
- [x] Реализован и host-tested read-only PT0 walker с проверкой `READ/EXEC` для каждой страницы основного и вложенных IB; hardware-снимок всё ещё нужен для фактического результата.
- [ ] Снять и записать результат диагностики **PT0**: `CP_GFX_HQD_VMID=0`, фактическая база таблицы и полный walk для VA данных IB. Проверить каждую ступень таблицы, конечный PTE, права и все страницы диапазона IB; сверить, что ME может прочитать весь IB, а не только заголовок `INDIRECT_BUFFER` из ring.
- [ ] Если PT0 корректна, снять гипотезу о пропущенном отображении и перейти к следующему звену: разбор PM4/IB, состояние ME/PFP, doorbell и позиция RPTR. Не объявлять причину найденной только по отсутствию fault.

Исходное состояние на 11 декабря 2026: диагностическая сборка F `4BEC59D9` подготовлена для чтения PT0, но фактический вывод ещё не получен. Теперь `hangPtesLocked()` вызывает read-only `hangPt0Range()` для основного и вложенных IB: walk проходит каждый 4-КиБ лист в пределах лимита, логирует ступени, PTE и READ/EXEC и не меняет таблицы. Этот код доказывает только то, что будет прочитано и проверено при запуске; hardware-снимок всё ещё нужен, чтобы узнать реальные значения и доступ CP.

### Queue, sequence, watchdog и TLB recovery

- [x] Один монотонный sequence epoch на mock/real очереди; старые `WaitSeq` допустимы, новые sequence продолжают тот же счётчик. Есть host-проверки overflow и переходов.
- [x] `lastProgress` инициализируется при adopt и первом pending submit после idle; queue host-тесты проверяют оба случая.
- [x] TLB timeout запрещает новые submit и удерживает не подтверждённые ресурсы; host/native-source tests проверяют отказобезопасный путь.
- [x] Offline recovery contract возвращает Running только после drain, полной VMID invalidation, retry submit/fence и framebuffer proof; reset recovery дополнительно требует повторный lifecycle всех блоков.
- [x] В hang snapshot сохраняются очередь, sequence, PM4/IB tree, регистры, fault/PT и VRAM ownership evidence; offline classifier не выбирает диагноз при невалидном snapshot.
- [ ] На стенде проверить фактические PT0/PM4/PFP/RPTR/TLB и реальную последовательность recovery; host-модель эти аппаратные данные не подтверждает.

### Базовая стабильность

- [ ] Зафиксировать baseline рабочей конфигурации 83D3: версии, build IDs, kext/plugin hashes, режим дисплея, показатели и известные ограничения.
- [ ] После безопасной стабилизации провести согласованный scroll-soak и определить, есть ли самопроизвольные reboot/hang; для каждого сбоя сохранить снимок до перезапуска.
- [x] Офлайн-тестами проверить отказ выделения и Vulkan command-buffer/render encoding: ошибка не публикует submit и возвращается вызывающему коду; live WindowServer/GPU-поведение требует стенда.
- [ ] Повторно снять GPU-06 **только для чтения** на целевом устройстве: актуальные VRAM, BAR0, owner arena, firmware/PSP, GART, rings, WB/fences, scanout buffers, поколения mappings и активные очереди. Read-only сборщики и VRAM registry уже есть в коде.

## Полная дорожная карта

### 1. Baseline и Recovery inventory

- [ ] Зафиксировать доказанно рабочий стек macOS: EFI/OpenCore, kext, plugin, firmware, 120/144 Гц режимы, производительность, регрессии и процедуру отката.
- [ ] Инвентаризировать именно установленный Tahoe 26.7.1 и его Recovery/BaseSystem: версии и build IDs, Kernel Collections, IOGraphics, IOGPU, IOAccelerator, загруженные extensions и доступные Metal bundles.
- [ ] Использовать подходящую текущей версии `kmutil` команду для состава коллекций. `kmutil showloaded` показывает загруженное, но сам по себе не доказывает отсутствие компонента в коллекции.
- [ ] Сохранить выводы и различать отсутствие файла, отсутствие в KC, отсутствие загрузки и отсутствие поддержки в окружении.

Четыре среды считать разными целями: OpenCore Picker использует UEFI GOP; FileVault Preboot — графику booter; Recovery/Installer — минимальную macOS; Login/Lock/Desktop — полный WindowServer и пользовательский GPU stack.

### 2. PhxCore: аппаратный lifecycle без обязательного `phxboot`

- [x] Offline-модель `PhxCoreModel` покрывает последовательность lifecycle, failure injection, quarantine, CPU fallback и отдельные proof contracts для queue/TLB и device-reset recovery.

- [ ] Описать фактический граф зависимостей IP-блоков по текущему `PhxBringup` и сверить его с первичными источниками для Phoenix/RDNA3. Сделано по коду: `PhxIpGraph` в `PhxCoreModel.h` — 7 блоков в порядке, который реально исполняет `full.sh`/`phxboot` (Pci → Psp → Gmc → Mes → Rings → Dcn → Accel), у каждого ребра указан источник в драйвере, `phxIpOrderValid()` доказывает порядок, `phxIpReadyFor()` проверяет готовность транзитивно; host-тест `test_phx_core_model` сверяет порядок и отказы. Осталось: сверить рёбра с первичными источниками (Linux amdgpu/phoenix) и заменить «порядок исполнения» на доказанную зависимость там, где это расходится.
- [ ] Сформировать управляемые состояния устройства: PCI attached → firmware ready → memory ready → engines ready → display/accel ready → running; точный порядок определяется доказанными зависимостями, а не этим эскизом.
- [ ] Перенести критическую инициализацию и проверки из userspace-оркестрации в lifecycle драйвера поэтапно. Сбор, декодирование и компиляцию шейдеров, Mesa и высокоуровневый runtime оставить в userspace.
- [ ] Убрать зависимость обязательной firmware от `/Users/Shared/gpu`: выбрать поддерживаемый способ ранней доставки и проверить целостность/версии каждого образа.
- [x] Для каждого этапа определить timeout, отказобезопасное состояние, диагностические данные и способ отката; ошибка ускорителя не должна автоматически уничтожать рабочий framebuffer. Определено в `PhxCoreModel.h`: `PhxStagePolicy` на каждый блок графа с бюджетом, который уже действует в ветке (`pspWaitTos(2000)`, watchdog full.sh 240 с, `wait_fb` 90 с, claim-loop 20 с), диагностической строкой-источником и флагом `keepsFramebuffer`; `PhxStageTimer::expire()` возвращает `Timeout` и отказобезопасное состояние — высшее из уже поднятых (при готовом Dcn остаётся `DisplayReady`, то есть рабочий framebuffer не снимается), ничего из поднятого не освобождается. Host-тест проверяет бюджеты, срабатывание на границе, все уровни деградации и запрет разоружённого таймера. Live-привод по-прежнему опирается на существующие watchdog'и; перенос этих бюджетов в сам драйвер — в пункте про per-IP recovery ниже.
- [ ] Встроенный firmware, per-IP recovery и killswitch вводить только после воспроизводимой базовой стабильности.

### 3. PhxDisplay: отделить DCN от конкретного framebuffer-класса

- [x] Offline-модель описывает timing/modes, connector/primary-plane atomic validation, физический размер, color-format gating, backlight, cursor, vblank/flip, power/DPMS и PSR ack/timeout; EDID/DPCD capability parsing, AUX retry semantics, refresh hysteresis, commit gating и отказобезопасный rollback покрыты host-тестами. Link training и фактические DCN-регистры остаются открытыми.

- [ ] Выделить аппаратное управление DCN из `PhxAMDFB`, сохранив текущий frontend рабочим.
- [x] Определить host-модели режима, коннектора, primary plane, timing, format/color state и atomic display commit; применение к настоящим DCN planes и внешним коннекторам требует native backend.
- [ ] В рамках проверяемого объёма описать EDID/DPCD/AUX/eDP, физический размер панели, HiDPI/scaling, яркость и питание панели, аппаратный курсор, gamma/CSC/gamut, 8/10-битные форматы, vblank, page-flip completion и внешние дисплеи. Сделано в моделях: EDID/DPCD/AUX-парсеры, `PhxDisplayCaps` (физический размер, HiDPI/scaling, backlight, cursor, hdr10/p3/nv12/p010, vblank, psr), flip-pending/latch и power/vblank в `PhxDisplayModel`, внешние коннекторы в `PhxDisplayTopology`; цветовой конвейер добавлен отдельно — `PhxColorPipeline` (gamma ramp 256/1024, CSC 3×3 с отказом на вырожденную матрицу, gamut SRGB/P3/Rec2020, глубина 8/10 и согласование с форматом), тест `test_phx_display_frontends`. Осталось hardware-only: eDP link training, реальные DCN-регистры, фактические цвета/яркость на панели.
- [ ] Разделить возможности панели и способности конкретного frontend; не считать наличие helper-кода для HDMI/DMUB доказательством работающего внешнего выхода.
- [ ] Отдельно проверить DPMS и system sleep/wake. До испытаний зафиксировать, кто владеет carve-out, как drain-ятся очереди и как подтверждается возвращение scanout.

### 4. Ранний framebuffer и Recovery

- [x] Host ABI adapter предоставляет отдельные типы PhxAMDFB, IONDRV и AppleParavirt с проверяемыми prepare/publish/drain/mode/rollback lifecycle; Recovery KC и реальный IONDRV ABI этим не подтверждены.

- [ ] Сначала определить, какие IOGraphics frontend реально доступны в локальных Recovery KC и каковы их ABI/lifecycle.
- [x] Реализовать IONDRVFramebuffer как отдельный frontend к PhxDisplay; недоступные в host-среде части закрыть явным ABI adapter и офлайн-моделью lifecycle. Сделано: `PhxFrontendKind::IONDRVFramebuffer` + `PhxFrontendAdapter` с явными `PhxFrontendOps` (prepare/publish/unpublish/drain/setMode), состояниями `Detached → Prepared → Published → Failed`, отказом на неполный ops и тестами в `test_phx_display_frontends`. Реальный IONDRV/R1 ABI остаётся hardware-only (см. пункты Recovery inventory).
- [ ] **R1 — основная первая цель:** код штатного Recovery получает framebuffer с корректными цветами, EDID/режимами, яркостью и курсором без зависимости от установленной системы; офлайн-модель проверяет init/failure/rollback пути.
- [ ] **R2 — последующая цель:** отдельные GPU-операции в Recovery, только если Recovery предоставляет нужный runtime и PhxCore может безопасно поднять соответствующие блоки.
- [ ] **R3 — условная цель:** полноценный Metal в Recovery зависит от наличия совместимых user-space bundles и системных компонентов. Наличие одного EFI kext этого не гарантирует.
- [ ] **R4 — альтернативная цель:** собственная сервисная macOS на внешнем носителе с nullarc-x, браузером и диагностикой; не смешивать её со штатным Apple Recovery.
- [ ] Не выдавать нормальный framebuffer Recovery за 120 FPS композиции. Не считать FileVault Preboot или OpenCore Picker обычной macOS-средой.

### 5. PhxPresent: единая транзакция вывода

- [x] Offline `PhxPresent` проверяет формат/layout/colorspace/backing, generation, выбор direct/GPU/DMA/CPU пути, write/fence/flip/latch и quarantine неизвестного исхода.

- [ ] Убрать владение физическим scanout buffer и latch из Metal-плагина: это ответственность display scheduler.
- [x] Описать транзакцию, включающую ссылку на buffer, pixel format, colorspace, width/height/pitch, render fence, target vblank и generation. Сделано: `PhxPresentTransaction` в `PhxPresent.h` (bufferIndex, `PhxSurface` с format/colorspace/width/height/pitch и render+dma fence, retired fences, targetVblank) и `phxValidateTransaction()` — единая проверка перед lease: индекс буфера, vblank, путь/формат/поколение через `phxChoosePresentPath`, `FencePending` по обоим fence'ам; host-тест `test_phx_mode_present` покрывает все отказы.
- [x] Формализовать состояния буфера `FREE → WRITING → READY → FLIP_PENDING → SCANNING → FREE`; неопределённые аппаратные исходы переводить в `QUARANTINED`. Сделано: `PhxBufferState` и переходы `beginWrite`/`markReady`/`queueFlip`/`latch`/`abortFlip` в `PhxPresent.h`; `abortFlip` без доказанного no-latch или с неушедшим fence уводит буфер в `Quarantined`; покрыто `test_phx_mode_present`.
- [x] Возвращать буфер в FREE только после доказанного завершения DMA и подтверждения, что DCN больше его не сканирует. Сделано: `latch()` отпускает предыдущий `Scanning`-буфер только при `dmaFence <= retiredDmaFence`, иначе `Quarantined`; новый буфер сразу становится `Scanning`. Тест `test_phx_mode_present` проверяет оба исхода.
- [x] Поддержать осознанный выбор пути: direct scanout; GPU resolve/conversion; SDMA/CP DMA; CPU fallback. Выбор зависит от фактической совместимости ресурса, формата и размещения, а не от имени процесса, lock/unlock или состояния демона. Сделано: `phxPlanMode`/`phxChoosePresentPath` (`requested`/`effective`/`reason`, fallback при неготовности direct-scanout или fault), матрица профиль×режим×сценарий (225 строк) и `test_phx_mode_present`.
- [x] Обрабатывать BGRA8, `l10r`/10-bit, размер, pitch, colorspace и scaling как свойства ресурса. Недопустимые форматы должны явно отклоняться или конвертироваться. Сделано: `PhxPixelFormat`/`PhxSurface` (format, width/height, pitch, colorspace), row-bytes и 10-bit/HDR gating в `PhxPresent.h`; отклонение — `InvalidFormat`/`InvalidLayout` в `phxChoosePresentPath`, покрыто `test_phx_mode_present` и `test_phx_offline_matrix`.
- [ ] Устранить зависимости от пользовательской сессии, SecureUI/обычного desktop и состояния WindowServer там, где они скрывают неправильный lifecycle. Не начинать TMZ/protected-memory проект без отдельного доказательства необходимости.

### 6. Производительность и direct scanout

- [x] Существующие host-контракты сохраняют CPU/GPU-copy fallback и не выбирают direct scanout, если caps/layout/generation не подтверждены. Физический zero-copy и latency не утверждаются без измерений.

- [x] Сохранить текущие проверенные CPU/GPU copy пути как fallback до доказательства лучшего пути. Сделано: `phxPlanMode`/`phxChoosePresentPath` при неготовом direct-scanout или инжектированном отказе выбирают `CpuCopy` с `fallback=true`, GPU-copy не удалён; покрыто `test_phx_mode_present` и матрицей 225 строк.
- [ ] Исследовать выделение scanout-compatible render targets в UMA и возможность рендерить WindowServer-композицию непосредственно в буферы вывода.
- [ ] До любых изменений проверить полную карту физических диапазонов и совместимость backing/pinning/coherency; обычные RAM-страницы не считать автоматически доступными DCN.
- [ ] Цель — убрать обязательную копию кадра там, где это безопасно. Zero-copy не является заранее обещанным результатом; промежуточный GPU resolve в собственный BO допустим.
- [ ] Сравнивать latency и пропускную способность по одной методике, отдельно учитывая render completion, копию, vblank/latch и фактическую смену scanout.
- [ ] Снизить лишние синхронные ожидания и копии, не ухудшая корректность кадров, input latency и стабильность.

### 7. Дополнительные графические возможности

Это отдельные этапы после стабильного PhxCore/PhxDisplay/PhxPresent:

- [x] Offline-модель проверяет HDR/10-bit gating, P3, NV12/P010, H.264 VCN command/fence lifecycle, DMUB timeout/PSR и refresh hysteresis; hardware/color/runtime integration остаётся открытой.

- [ ] **HDR/EDR:** публикация возможностей Metal, поддержка BGR10A2/10-bit scanout и корректная цветовая цепочка с безопасным возвратом к 8-bit.
- [ ] **Частота обновления:** согласовать режимы панели, vblank и Metal presentation; динамическую частоту вводить с гистерезисом и проверкой реального поведения панели.
- [ ] **Видео overlay:** отдельная DCN plane для NV12/P010, после проверки цветов и владения поверхностями.
- [ ] **VCN 4.0.2:** сначала исследовать/поднять H.264 VideoToolbox decode; расширять кодеки только после измерений и проверки runtime API.
- [ ] **DMUB/PSR:** отдельно проверить firmware command path и self-refresh панели; определить timeout и гарантированный выход из PSR.
- [ ] **Power/display:** завершить DPMS, panel/backlight lifecycle, аппаратный курсор, внешние дисплеи и корректные переходы режимов.

### 8. GPU recovery и отказобезопасность

- [x] Offline classifier различает queue/wave/VM-TLB/firmware/display/reset только при valid snapshot; recovery model удерживает quarantine до retry fence и проверенного framebuffer.

- [x] Различать остановившуюся очередь, локально исполняющуюся волну, VM/TLB hang, потерю firmware, ошибку display engine и полный GPU reset. Сделано: `PhxHangEvidence` + `phxClassifyHang` с приоритетами (reset > firmware > VM/TLB > display > wave/queue) и `Unknown` при невалидном snapshot; все классы покрыты `test_phx_core_model`.
- [x] При timeout остановить новые submit, изолировать неисправный контекст, сохранить framebuffer если возможно и определить минимальную область recovery. Сделано в модели: `fenceStall`/`tlbTimeout` переводят `PhxCoreModel` в `Faulted` с `RuntimeTlb`/`RuntimeFence`, новые submit отклоняются, `quarantined()` удерживает ресурсы, `cpuFallback()` сохраняет кадр; проверено `test_phx_core_model` и сценарием tlb-timeout матрицы.
- [x] Реализовать queue recovery и/или reset по IP-блокам только с доказанным порядком повторной инициализации и сохранением целостности APU. Сделано на уровне модели: `PhxResetRecoveryProof` требует reset ack, готовые firmware/memory/engines/display, drain очередей, сохранённый CPU framebuffer, все VMID invalidated и retry fence; 5 комбинаций full-accel проходят в матрице. Аппаратный per-IP reset остаётся hardware-only пунктом.
- [x] Recovery считается успешным только после повторного submit и завершившегося fence, с проверенным framebuffer и без reboot. Простое снятие latch или возврат Ready не является успехом. Сделано: `PhxCoreModel::recover(PhxRecoveryProof)` принимает только `queuesDrained` + все VMID invalidated + `retrySequence`/`retiredFence` + `framebufferVerified`, иначе `InvalidState`/`BackendFailed`; тесты `test_phx_core_model`.
- [x] Если восстановление не доказано — оставить GPU отключённым/изолированным, удержать ресурсы и сохранить возможность CPU/framebuffer fallback. Сделано: при неполном proof модель остаётся `Faulted` с `quarantined()` и `cpuFallback()`, BO не освобождаются (`test_native_bo_lifetime`), выдача снимается только после полного proof.

## Исследовательские направления и реализация

- IONDRV — приоритетный отдельный frontend и implementation spike для раннего framebuffer.
- AppleParavirtGPU — реализовать изолированный protocol/backend adapter и офлайн-модель команд; наличие компонентов в нашей Recovery остаётся hardware/OS inventory fact, не гарантирующим R1.
- AMDRadeonX6000/660M и NootedRed — источники архитектурных идей для IOGraphics/display; GFX10.3/RDNA2 не считать drop-in заменой GFX11/RDNA3.
- Полный перенос Linux AMDGPU в kext не является текущей целью. Использовать первичные реализации как поведенческий референс; не переносить GPL-код в проект без отдельного лицензионного решения.
- Для каждого spike заранее указать срок/объём, проверяемую гипотезу и критерий прекращения.

## Порядок приоритета

1. Закрыть диагностику PT0 и непосредственные queue/sequence/watchdog/TLB вопросы; зафиксировать baseline и карту GPU-06.
2. Собрать Recovery inventory и проверить доступные frontend-компоненты.
3. Подготовить изоляцию PhxDisplay и PhxCore по текущим интерфейсам, без одновременного большого рефакторинга.
4. Проверить R1 через подходящий IOGraphics frontend на отдельном экспериментальном пути.
5. Формализовать и внедрить PhxPresent lifecycle поверх сохранённого рабочего RADV.
6. После этого исследовать direct scanout и дополнительные пути вывода.
7. Отдельно закрывать R2/R3/R4, GPU reset, power, HDR, частоту, overlay и VCN по их зависимостям.

Проверки стабильности и откат нужны на каждом этапе, а не в конце всей дорожной карты.

## Переключаемые режимы и офлайн-проверка

Финальную проверку сделать простой для повторения и сравнения. Одна точка управления должна выбирать профиль kext и режимы активного драйвера; переключение не должно требовать ручного редактирования нескольких файлов.

- [x] Описать профили `off`, `bringup-diagnostic`, `display-only`, `full-accel`, `recovery-framebuffer` с составом компонентов, политикой режима, активацией и безопасным rollback; `phxctl` выбирает boot request. Автоматическая правка OpenCore/Recovery KC намеренно не входит в host control surface.
- [x] Описать режимы `diagnostic`, `cpu-fallback`, `gpu-copy`, `direct-scanout`, `auto`; offline planner сообщает fallback reason, а commit проверяет допустимость плана.
- [x] Дать `phxctl profile|mode list|status|set|rollback`; offline commit переключает владельца только после drain и display idle. Kext composition выбирается reboot-профилем, не динамической выгрузкой.
- [x] Генерировать profile source/artifact hashes и состояние выбранного backend; профиль rollback хранит предыдущий выбор.
- [x] Описать `PhxHardwareOps` контракт для MMIO, памяти/VM mapping, queue/fence, vblank и firmware; host-тесты явно выбирают `HostModel`, а native/unspecified backend не принимается как подмена.
- [x] Перевести BAR5 `rreg/wreg` на native `PhxHardwareOps` adapter с проверкой выравнивания и границ aperture; callbacks общего `PhxMmioWindow` host-tested.
- [x] Перевести оставшиеся native memory/VM, queue/fence, vblank и firmware call sites на `PhxHardwareOps`. Сделано: MMIO (`rreg/wreg` через `PhxMmioWindow`), memory allocate/release BO, offset-aware `vmMapRange`/`vmUnmapRange`, `submitIb` (IB-submit), `retiredRead` (`doWaitSeq`), `fenceWaitRange` (ожидание места в кольце), `vblankRead` (`NVDisplayPipe::isTransactionComplete`), `firmwareLoad`/`firmwareRelease` (драйвер держит копию образа в `fwImg[]`, `loadIpFw` снимает staged-диапазон из `fw_buf` и читает его обратно через контракт; счётчики `gFwVerified`/`gFwMismatch`). Вне контракта осознанно осталась только сама запись байтов в `fw_buf` через BAR0 (`fwStage`): операции «device-memory copy» в ABI нет.
- [x] Собрать с MacKernelSDK и проверить production-контракт (2026-12-11, MacKernelSDK `3f750085`): `PhxBringup 1022913C` (инжектится OpenCore, без подписи — штатно) и `PhxAccel 0AB30AD6` (`codesign --verify --strict` OK) собраны; `HostModel` в прод-бинарях — 0 вхождений, host-модели остаются только в тестах.
- [x] Расширить существующий offline test suite: fake device, deterministic queue/display model и fault injection для alloc failure, stalled fence, TLB timeout, stale generation, invalid format, overlap, suspend/DPMS и отказа backend. Проверять все режимы и переходы между ними.
- [x] Добавить один воспроизводимый entry point для полного набора offline-проверок и итоговый отчёт по режимам/сценариям. Не запускать на физическом GPU неявно.

## Исполнение и финальный аудит

- Вести работу в изолированной ветке `codex/hang-recovery-2026-12-11`; разрешены многослойный рефакторинг и новые офлайн-тесты во всех перечисленных компонентах.
- Реализовать все этапы в коде, не останавливаться на архитектурных заметках. Закрыть queue/VM invariants, затем завершить ownership и интерфейсы PhxCore, PhxDisplay, PhxPresent, PhxMetal, Recovery frontends, power/media и reset/recovery.
- Запускать доступные сборки и offline-тесты по мере изменений; при отсутствии нужного SDK явно отделять непроверенную компиляцию kext от пройденных host-моделей.
- [x] Повторный аудит после последних изменений: повторно проверены PT0 permissions/ranges, EDID/AUX/DPCD bounds, VRAM idempotency, surface leases/timeouts, display connector/plane atomic commit и modeset generation, native BAR5 MMIO binding, mode rollback, reset recovery и lifecycle cleanup/quarantine. Новый `test_native_stop` подтвердил сохранение ops/mapping при quarantine и очистку при штатном stop; `PhxMmioWindow`, display topology и hardware-op тесты прошли под ASan/UBSan. Финальный `make -B test-offline` от 11.12.2026 прошёл: 87 Python-тестов / 22 набора, 22 C++ test binaries, 225 строк матрицы, 10 переходов на CPU fallback, 5 успешных device-reset recovery и 80 profile-gated N/A. `git diff --check` чистый; kext compilation остаётся непроверенной из-за отсутствующего MacKernelSDK; полный отчёт — `build/offline-report.md`.
- [x] Зафиксировать отсутствие MacKernelSDK в checkout: сборка kext не подтверждена; это не заменено результатом host-тестов.
- [x] 2026-12-11, после появления SDK: `make -B test-offline` снова PASS (87 python / 22 набора, 22 C++, 225 строк), `tools/rebuild-phxbringup.sh … both` собрал `PhxBringup 1022913C` и `PhxAccel 0AB30AD6`; подпись `PhxAccel` проверена, `PhxBringup` штатно без подписи (OpenCore); `HostModel` в прод-бинарях отсутствует. Прежняя запись про отсутствие SDK относится к checkout без него.
- [ ] Когда стенд и SDK доступны, собрать/загрузить итоговые kext, выполнить PT0/Recovery/display/soak проверки и повторить hardware-only аудит.
- [x] В финале оставить матрицу `профиль × режим × сценарий`, команды запуска, ожидаемые результаты и точный перечень hardware-only проверок, которые останутся до появления стенда: `docs/FINAL_ACCEPTANCE.md` (матрица и артефакты `build/phx-profile-mode-scenario-matrix.txt`, `build/offline-report.md`, `build/offline-test.log`; команды; ожидаемые 87/22/225/10/5/80; список hardware-only).

## Критерии завершения проекта

- Рабочий Metal/RADV сохраняет стабильную композицию, рабочий fallback и документированный способ отката.
- Режимы драйвера и профили kext выбираются единым удобным интерфейсом; все комбинации, доступные офлайн, проходят детерминированные проверки.
- Инициализация GPU и display lifecycle не требуют обязательной оркестрации пользовательским `phxboot` для целевого раннего framebuffer.
- Recovery R1 подтверждён на фактическом BaseSystem нужной версии; R2/R3/R4 имеют отдельные статусы и не подменяют друг друга.
- Буферы и аппаратные ресурсы имеют явного владельца, проверенные поколения и fence/latch semantics.
- Путь вывода корректно выбирается по формату/layout/backing, а ошибки и timeouts приводят к безопасному fallback.
- Hang либо восстанавливается доказанно без reboot, либо корректно изолируется без ложного статуса Ready и без опасного освобождения ресурсов.
- Результаты производительности, power, display и recovery подтверждены раздельными воспроизводимыми офлайн-сценариями; все непроверенные аппаратные свойства явно отмечены до тестов на реальном стенде.
- После завершения реализации проведён повторный аудит кода, исправления внесены, затронутые offline-проверки повторно пройдены.
