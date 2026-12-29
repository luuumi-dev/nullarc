# 780M-Audit: исправления и готовность к деплою (2026-12-17, обновлено 2026-12-18)

## Объём

Закрыт весь реестр дефектов 780M-Audit (28 пунктов: 8 Metal, 7 memory, 6 display, 6 power, 1 video V1) и
реализована хост-проверяемая часть разделов V2–V5 (VCN: профиль/прошивка/план, состояния движка, версионированный
ABI, поверхность и очередь сессии, инструмент `vcnprobe`, аудит заголовков MediaExtension).

- MEM-6 закрыт как недостижимый: после MEM-5 объявляется только ring 0 (`available_rings &= 1u`), вторая очередь не может быть использована; структурная межочередная зависимость — при отдельном включении второй очереди.
- D5 закрыт минимально: атомарные `conn`/`hb_ok`/`state` в `nvmtl_scanout.c`, close снимает `conn` до закрытия порта.
- V2–V5: подробности реализации и явная граница «хост-проверено / требует железа» — в `docs/PHX_VIDEO_V2_V5.md`. Аппаратное программирование VCN (MMIO/PSP/реальное декодирование) относится к этапу деплоя и проверки на 83D3; до самопроверки движка `QueryVideoCaps.ready = 0`, `PHXN_INFO_VIDEO` не выставлен, видео-селекторы 40..43 отвечают пустым caps или Unsupported, Mesa отдаёт нулевые видео-caps.

## Доказательства исправлений

Запуск `python3 tools/phxctl/verify_audit_fixes.py` — **RESULT: ALL PASS**: MT-01..MT-08, MEM-1..MEM-7, D1..D6, PM1..PM6, V1, V2-profile, V2-firmware, V2-plan, V2-engine, V3-abi, V3-kext, V3-mesa, V4-surface, V4-ops, V5-client, V4-tool.

- Mesa (`mesa-phoenix`, 9 файлов, +290/−33): `0008` и `0009` применены — повторный `git apply --check` для обоих падает; `git apply --reverse --check` для `0009-radv-transactional-upload.patch` проходит; `0008` помечен в `ac_darwin_drm.c` (`/* Unpublish before BO_FREE... */`, BO_FREE после снятия из `bos[]`), reverse-check 0008 не проходит только потому, что последующие правки MEM-1 изменили контекст того же hunk (строки 936+). Маркеры на месте: `ac_darwin_drm.c` (`Unpublish before BO_FREE`, `if (r2 == -EBUSY)`, `available_rings &= 1u`, `AMDGPU_HW_IP_VCN_DEC`, `AMDGPU_INFO_FW_VCN`, нулевой `AMDGPU_INFO_VIDEO_CAPS`), `radv_amdgpu_bo.c` (`pending_bo_free`, `alternate MAP`), `radv_cmd_buffer.c` (`vk_command_buffer_has_error`).
- Проба `memory_probes.py` после правок: `handle reuse: free=0 create=0 kernel_live=1 table_live=1`, `busy: rejected=1 kernel_live=1 table_live=1`, `upload: first=0 second=0 null=1 added=0 destroyed=1`.
- `make -B test-offline`: **PASS** — 113 python-тестов / 23 набора, **23** C++ бинаря (добавлен `test_phx_vcn`), 225 строк матрицы.
- `src/phxbringup` и `mesa-phoenix` пересобраны после правок V2–V5; kext переподписан (`codesign --verify --strict` OK).

## Артефакты (собраны и подписаны)

| Артефакт | UUID / SHA-256 |
|---|---|
| `src/phxaccel/build/PhxAccel.kext/Contents/MacOS/PhxAccel` | UUID `37D94CEE-6956-335B-92C2-64B7C12959BA`; sha256 `1c080617fda711a5fb1ea61290c9d4c99acf6b92bbbc2049d03ddc55fe42ff1c`; ad-hoc signed, `codesign --verify --strict` OK |
| `src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup` | UUID `194FA53A-6001-32F1-A117-0DAA719FEFE4`; sha256 `9feefd29ecc1f34c1ce7f9aae1bbf7a2b1c3e4bc63beb8bc95f15a82baba15b0`; ad-hoc signed, verify OK (пересобран с V3-видео-селекторами) |
| `src/nmplugin/NVMTLDriver.new` | sha256 `fc919501757ec1332e146ae98d1ad0f775272e41719d03cb932b59a2d418c726` |
| `mesa-phoenix/build/src/amd/vulkan/libvulkan_radeon.dylib` | sha256 `e799fe95df6d4ad0bcd0f8927a31a34c2a644cb6b5dac6a463d16a0b1865a785` (пересобран с V3-правками видео-caps) |
| `build/vcnprobe` | хост-инструмент планирования VCN (`make vcnprobe`), в деплой не входит |

## Деплой на 83D3 (после готовности; выполняется с мака)

1. `./tools/phxctl/deploy_phxbringup.sh user@host` — EFI (с бэкапом), вступает в силу после ребута.
2. `./tools/phxctl/deploy_phxaccel.sh user@host` — /Library/Extensions + AuxKC (подпись staged-копии, проверка).
3. `./tools/phxctl/deploy_plugin.sh user@host` — `NVMTLDriver.new` в `NVMTLDriver.bundle` + подпись.
4. Mesa RADV: `scp mesa-phoenix/build/src/amd/vulkan/libvulkan_radeon.dylib user@host:/tmp/`, затем на ноуте `cp` в `/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib` и `codesign --force --sign -` (как в `tools/phxctl/inst_plugin.sh`).
5. Если macOS спросит подтверждение нового kext — подтвердить в System Settings → Privacy & Security; затем ребут.
6. После бута: `kmutil showloaded | grep -Ei 'phx|nmx'` → UUID `37D94CEE`/`194FA53A`; `phxboot.log`: `armed and released`/`done`; ноль новых `.panic`.
