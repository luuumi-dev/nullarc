# Установка nullarc-ng

[English](INSTALL.md) · **Русский**

nullarc-ng — экспериментальная альфа-версия, она работает в ядре и внутри WindowServer. Прежде чем начать,
оставьте себе путь назад: вторую загружаемую macOS или установочную флешку и копию папки EFI.

## Что нужно

| | |
|---|---|
| Видеокарта | AMD Radeon 780M, 760M или 740M (Phoenix/Hawk Point; PCI 1002:15bf, 15c8, 1900, 164e). Проверено на Lenovo IdeaPad Pro 5 83D3 (Ryzen 7 8845H, OLED 2880×1800 120 Гц, macOS Tahoe 26.7.1). |
| macOS | Tahoe 26, установлена и загружается через OpenCore. |
| OpenCore | Рабочая сборка для вашей машины: как минимум Lilu, VirtualSMC и AMFIPass, остальные кексты — из `EFI/OC/REQUIRED_KEXTS.md`. Не используйте серийники из `EFI/OC/Sample.plist`. |
| Пакет | `nullarc-ng-780M-v0.1.0-alpha-x86_64.zip` (релиз nullarc-ng v0.1.0-alpha), распакованный. Внутри весь стек, прошивки, инструменты и этот установщик. |

## 1. Установка

В Терминале, в распакованной папке:

```sh
unzip nullarc-ng-780M-v0.1.0-alpha-x86_64.zip
cd nullarc-ng
sudo ./install.sh --check   # необязательно: только проверки, ничего не меняет
sudo ./install.sh           # установить всё; WindowServer рисует рабочий стол на GPU
```

Запуск без ключей — полная установка в одно действие:

1. **OpenCore** — обходит все EFI-разделы (поэтому отдельный диск с OpenCore тоже находится), выбирает
   раздел с `EFI/OC/config.plist` и сохраняет копию `config.plist` и текущего `PhxBringup.kext` в
   `EFI/OC/Backups/nullarc-ng-<время>/`. Если OpenCore найден на нескольких EFI, установщик
   останавливается и просит `--efi-esp diskXs1`, а не угадывает. Копирует `PhxBringup.kext` в
   `EFI/OC/Kexts/`, добавляет (или обновляет) запись в **Kernel → Add**, дополняет `boot-args` нужными
   параметрами `amfi=0x80 amfi_get_out_of_my_way=0x1 -amfipassbeta phxdebug=1`, ставит
   `csr-active-config` = `7F080000` (и добавляет оба ключа в **NVRAM → Delete**) и
   **Misc → Security → SecureBootModel** = `Disabled`. Результат проверяется `plutil`; при любой ошибке
   восстанавливается резервная копия.
2. **Запуск GPU при загрузке** — кладёт `phxboot.sh`, `full.sh`, `bringup5.sh`, `kinst.sh`, `phxctl`,
   `mesboot` и девять файлов прошивок GPU в `/Users/Shared/gpu`, а также LaunchDaemon
   `local.phxboot`.
3. **Драйвер ядра** — устанавливает `PhxAccel.kext` в `/Library/Extensions` и пересобирает
   вспомогательную коллекцию кекстов (Aux KC; старая копия сохраняется в бэкап).
4. **Metal + RADV** — устанавливает `NVMTLDriver.bundle` и `nvmtl/` (нашу Mesa RADV, загрузчик Vulkan,
   ICD-манифест и `nvrm610.conf`) в `PhxGPU`, подписывает плагин и создаёт ссылки из
   `/Library/GPUBundles`.
5. **WindowServer** — взводит `nvram phxfb-boot=1`, создаёт `/Users/Shared/gpu/phxboot-m2` и убирает старый
   kill switch, чтобы рабочий стол после перезагрузки работал на 780M. Если записать NVRAM не удалось (SIP на
   текущей загрузке ещё включён), установщик скажет об этом: просто запустите его ещё раз после перезагрузки.

> **Перед перезагрузкой включите автоматический вход** (Системные настройки → Пользователи и группы →
> Автоматический вход). С WindowServer на GPU окно входа может оказаться чёрным; автоматический вход
> избавляет от этой ловушки. Установщик предупредит, если он выключен.

> `amfi=0x80` позволяет WindowServer загрузить драйвер с ad-hoc подписью. Он отключает проверку библиотек во
> всей системе: перестаёт работать видео с FairPlay (Apple TV+, Netflix в Safari), а некоторые приложения,
> проверяющие подписи, могут не запуститься. Установщик не кладёт в комплект Lilu, VirtualSMC и AMFIPass —
> поставьте их из официальных релизов, если их ещё нет в вашем OpenCore.

### Ключи

| Ключ | Что делает |
|---|---|
| *(без ключей)* / `--windowserver` | Всё перечисленное выше: рабочий стол рисует 780M. |
| `--apps-only` | Системная часть ставится так же, но WindowServer остаётся на фреймбуфере прошивки; Metal-приложения получают GPU. Удобно, если не хотите автоматический вход и риск чёрного экрана входа. |
| `--no-efi` | Не трогать OpenCore; `PhxBringup` уже должен быть в `EFI/OC/Kexts` и настроен в OpenCore (boot-args и SIP). |
| `--check` | Проверить пакет, ОС, GPU, подписи и текущее состояние OpenCore; ничего не менять. |
| `--efi-esp diskXs1` | Использовать этот EFI-раздел, если `EFI/OC/config.plist` найден на нескольких (например `disk0s1`). |

## 2. Первая загрузка

1. Перезагрузитесь. При первой загрузке запуск GPU занимает до пары минут после включения.
2. Если macOS заблокирует новый кекс или попросит разрешить его, откройте **Системные настройки → Конфиденциальность
   и безопасность**, разрешите и перезагрузитесь ещё раз. Если после загрузки, где кекс ещё не был подтверждён,
   появился `/Users/Shared/gpu/phxboot-off`, запустите `sudo ./install.sh` из папки пакета ещё раз.
3. Проверка:

```sh
tail -n 5 /var/log/phxboot.log                 # должен заканчиваться "done"
ioreg -l | grep phx-build                      # PhxBringup подключён (build N)
sysctl debug.phxfb_published debug.phxfb_latched  # растут, пока меняется картинка
```

На пути GPU-копирования `debug.nvaccel_iop_ok` может стоять на месте; счётчики показа кадров —
`debug.phxfb_published` и `debug.phxfb_latched`, они растут, пока меняется картинка. В «Информации о
системе → Графика/Мониторы» должны быть **AMD Radeon 780M** и **Metal Support: Metal 3**.
Когда новый вид эффекта появляется впервые, его шейдер переводится и компилируется: один раз будет пауза
1–3 секунды, дальше он берётся из кэша на диске.

С `--apps-only` Metal на GPU получают только приложения, а рабочий стол остаётся на фреймбуфере прошивки.
Позже можно запустить `sudo ./install.sh`, чтобы перевести WindowServer на GPU.

## Куда всё ставится

| Что | Куда |
|---|---|
| `PhxBringup.kext` и запись в OpenCore | `EFI/OC/Kexts/PhxBringup.kext`, `EFI/OC/config.plist` |
| Резервная копия старых `config.plist` и `PhxBringup.kext` | `EFI/OC/Backups/nullarc-ng-<время>/` |
| Запуск GPU при загрузке (`phxboot.sh`, скрипты, `phxctl`, `mesboot`) и прошивки | `/Users/Shared/gpu` |
| LaunchDaemon, который запускает его при каждой загрузке | `/Library/LaunchDaemons/local.phxboot.plist` |
| `PhxAccel.kext`, собранный в Aux KC | `/Library/Extensions` |
| Плагин Metal `NVMTLDriver.bundle` и Mesa RADV `nvmtl/` | `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU`, ссылки из `/Library/GPUBundles` |

Плагин лежит в `/System/Library/CoreServices`, потому что песочные GPU-процессы (Safari, Chromium) могут
загружать код только из системных путей. Эта папка — firmlink на раздел Data: запечатанный системный раздел
не меняется.

## Если что-то пошло не так

phxboot страхует каждую загрузку:

- загрузку, где запуск GPU не дошёл до конца, он замечает на следующей: та проходит без GPU и создаёт
  `/Users/Shared/gpu/phxboot-off`;
- если WindowServer на GPU падает или зависает 3 раза за 90 секунд на охраняемой первой загрузке, phxboot
  возвращает фреймбуфер прошивки и перезагружает Мак;
- позже в сессии два отчёта о зависании WindowServer за 2 минуты вызывают перезагрузку, а три такие
  перезагрузки за 2 минуты возвращают WindowServer обратно на фреймбуфер прошивки;
- фоновые нейросети (`mediaanalysisd`, `photoanalysisd`, `Spotlight`) на GPU не пускаются: их свёрточные
  ядра в тестах вешали GPU. Они работают на процессоре, как и без драйвера.

Выключить GPU вручную: `sudo touch /Users/Shared/gpu/phxboot-off` и перезагрузка. Включить обратно:
`sudo rm /Users/Shared/gpu/phxboot-off` и запустить `sudo ./install.sh` (или перезагрузиться). Если macOS
перестала загружаться, загрузитесь без PhxBringup: верните резервные `config.plist` и `PhxBringup.kext` из
копии EFI (или выключите запись в OpenCore), загрузитесь и запустите удаление.

## Обновление

Распакуйте новый пакет и снова запустите `sudo ./install.sh` (с тем же ключом). Установщик обновит
EFI-бэкап, заменит кексы, плагин, RADV и инструменты, сохранит кэши `aircache`/`spvcache`. Перезагрузитесь.
Если в описании релиза упомянут новый `PhxBringup.kext`, установщик сам скопирует его в EFI.

## Удаление

```sh
sudo ./uninstall.sh                    # системные файлы + запись и кекс PhxBringup в OpenCore (с бэкапом)
sudo ./uninstall.sh --keep-efi         # только системные файлы; OpenCore почистить вручную
sudo ./uninstall.sh --efi-esp diskXs1  # выбрать EFI с OpenCore, если их несколько
```

Перед удалением записи и папки установщик сохранит `config.plist` и `PhxBringup.kext` в
`EFI/OC/Backups/nullarc-ng-uninstall-<время>/`. `boot-args`, `csr-active-config` и `SecureBootModel` он не
меняет — уберите или верните их в OpenCore сами, если они больше ничему не нужны.

Вспомогательная коллекция кекстов (Aux KC) пересобирается без `PhxAccel`, но со всеми остальными
находившимися в ней бандлами: целиком она не удаляется. Если безопасную пересборку проверить не удалось,
старая коллекция сохраняется, а удалятор останавливается с сообщением. В `/Users/Shared/gpu` удаляются только
поставленные скрипты, инструменты, прошивки и файлы состояния; `/Users/Shared/gpu/backup` и прочие ваши файлы
там остаются. После удаления перезагрузитесь.

## Что не входит в nullarc-ng

- **Звук:** в macOS Tahoe больше нет `AppleHDA.kext`. Одного AppleALC мало, AppleHDA нужно вернуть (это умеет
  OpenCore Legacy Patcher). nullarc-ng не распространяет программы Apple.
- **Батарея, Wi-Fi, Bluetooth:** обычные кексты хакинтоша, см. `EFI/OC/REQUIRED_KEXTS.md` (в репозитории —
  `hardware/REQUIRED_KEXTS.md`). SSDT в `extras/firebat-u6c/` — для эталонного Firebat U6C, не для Lenovo.
- **Пока не подтверждено:** аппаратное декодирование/кодирование VCN, системный сон / S4-гибернация, HDR/EDR и
  переменная частота обновления. Актуальный статус — в `GOAL.md` репозитория.
