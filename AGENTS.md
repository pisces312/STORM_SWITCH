# Правила разработки и публикаций для всех проектов ReiKatari

## Android debugging for Issue #136

- The `debug/mk8d-android` branch includes upstream tag `20.15.0` (`aaab38442f`) and retains its NCE permission handling and repeat limit. The 50cc freeze was reproduced on HONOR Magic8 with `20.11.0` and `20.13.0` diagnostics and reported again on the official `20.15.0` APK. The notification-channel change addresses a separate foreground-service startup crash.
- To use a shallow checkout, run `rtk git clone --depth 1 --single-branch --branch debug/mk8d-android https://github.com/pisces312/STORM_SWITCH.git` and add `upstream` as `https://github.com/ReiKatari/STORM_SWITCH.git`. Fetch an older baseline explicitly when needed, for example `rtk git fetch --depth 1 upstream tag 20.11.0`.
- Use the repository's Gradle Wrapper **8.13**, Android Gradle Plugin **8.9.1**, JDK **21**, compile SDK **36**, and NDK **28.0.13004108** (Clang 19). The Windows setup uses Android Studio's JBR **21.0.10** and SDK CMake **4.1.2**. Gradle reads the CMake version from `android.cmake.version` in `src/android/gradle.properties`. CMake 3.22.1 cannot handle `return(PROPAGATE ...)` in the dependency setup.
- Install CMake and the NDK side by side in the Android SDK. Set `JAVA_HOME` and `ANDROID_HOME` for the current shell and run the wrapper in `src/android`. Put an SDK override in the ignored `src/android/local.properties` if needed. For a standalone CMake installation, add `cmake.dir` there and keep its version aligned with the Gradle pin.

```powershell
$rtk = 'D:/software/rtk/rtk.exe'
$env:JAVA_HOME = 'D:/dev/AndroidStudio/jbr'
$env:ANDROID_HOME = 'D:/dev/android_sdk'
$env:CMAKE_BUILD_PARALLEL_LEVEL = '5'
$env:ORG_GRADLE_PROJECT_YUZU_ANDROID_ARGS = '-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_JOB_POOLS=compile_pool=5;link_pool=1 -DCMAKE_JOB_POOL_COMPILE=compile_pool -DCMAKE_JOB_POOL_LINK=link_pool'
Set-Location src/android
& $rtk cmd.exe /d /c 'gradlew.bat -Dorg.gradle.java.home=D:/dev/AndroidStudio/jbr :app:assembleMainlineRelWithDebInfo --console=plain --max-workers=3'
```

- A fresh checkout downloads dependencies into the ignored `.cache/cpm` directory. If fetching a dependency or its checksum times out, retry or reuse a cache from a successful build with the same pinned dependencies. The `20.11.0` and `20.13.0` source tags use the same CMake dependency inputs.
- Use the locally debug-signed `mainlineRelWithDebInfo` APK at `app/build/outputs/apk/mainline/relWithDebInfo/app-mainline-relWithDebInfo.apk`. Keep its matching unstripped `libyuzu-android.so` from `app/build/intermediates/cxx/RelWithDebInfo/<hash>/obj/arm64-v8a/`. Verify both ELF Build IDs with the NDK's `llvm-readelf --notes` before symbolizing any stack. Record the Git commit, APK SHA-256, and ELF Build ID together.
- Notify the owner before connecting Magic8. Select the verified ADB transport from `adb devices -l`. The diagnostic package `dev.storm_switch.relWithDebInfo` installs beside `dev.storm_switch`. Both can use `/sdcard/STORM SWITCH`. Keep test configuration and caches separate where possible, or back up the shared configuration before changing it.
- For a controlled retry, keep the firmware, game update, Turnip build, active per-game settings and cache conditions fixed. Record title-screen stalls separately from 50cc or 100cc confirmation stalls. Save the time of the A press, the screenshot and the game log before attaching NDK LLDB via `run-as`. Capture all threads, then detach and resample by host TID if the frame remains frozen. Archive those captures locally.

### Capture the MK8D native trace

The Android `relWithDebInfo` build enables the trace for program ID `0100152000022000`. Start the tag-filtered logcat capture before launching the game. Note the time of the A press, leave the capture running for at least 15 seconds after a stall, and save the screenshot and game log before attaching LLDB. Record whether the stall happened at the title screen or at the class selection.

```powershell
$adb = 'D:/dev/android_sdk/platform-tools/adb.exe'
& $rtk $adb devices -l
$transport = Read-Host 'Magic8 ADB transport ID'
& $rtk $adb -t $transport logcat -v threadtime -v year -v usec -s StormMK8D:I > mk8d-native-trace.txt
```

Each summary uses monotonic microseconds and reports total starts and finishes, then the change in those totals since the prior summary. `last` gives the latest start as `host_tid:sequence@time(args)`. `done` gives the latest completion as `host_tid:sequence@time/result`. `pending` gives the oldest observed in-flight span past its threshold. Sequence numbers are per host thread and event. The CPU summary also shows cumulative guest entries and returns for each guest core.

| Event | Arguments and result |
| --- | --- |
| `reschedule` | Target guest core mask in decimal |
| `guest_run`, `exit_guard`, `irq_hold`, `context_lock` | Guest core and guest thread ID. `guest_run` returns the CPU halt-reason bits |
| `irq_guard` | Guest core while waiting for the physical-core mutex |
| `param_lock`, `signal` | Guest core, target Android TID, guest thread ID. Parameter-lock result is whether the thread was running. Signal result is 0 for sent, 1 for already pending, 2 for target stopped, or negative errno |
| `dispatch`, `reply` | Audio server command ID and client guest thread ID. The third reply argument is its dispatch sequence. Results are raw Horizon codes |
| `handler` | Audio dispatch sequence and the packed service name, also shown as text in `service=` (up to 16 bytes) |
| `enqueue`, `submit`, `present_call` | Vulkan scheduler or frame tick. `submit` reports VkResult. A returned present call records host progress |
| `complete`, `wfi`, `query_not_ready` | Observed GPU tick and completion path (0 timeline, 1 fence). WFI gives driver ID and mobile-path flag. Query gives driver ID, first slot and count, with the mobile-path flag in the result |
| `cdma_enqueue`, `cdma`, `syncpt_inc`, `syncpt_wait` | CDMA enqueue gives channel, word count and queue depth. Processing gives channel, class and word count. Increment gives syncpoint ID, host value and channel. Host wait gives syncpoint ID, target and host value on entry |

The sampler writes once per second, with up to two detail lines per category per sample. A detail line records a lock or signal taking at least 5 ms, IPC or graphics work taking at least 50 ms, or a failed signal or submit. `extra` and `slow_suppressed` count events omitted by the rate limit. The existing NCE signal handlers and Vulkan completion paths drive the recorded state. The sampler adds no driver polling.

### Read NCE permission faults

- For the 50cc confirmation retry, select NCE and look for `nce_perm_fault`. Each guest core retains the first decoded write `SEGV_ACCERR` and, separately, the first `SEGV_ACCERR` that reaches the upstream repeat limit between one-second sampler ticks. Pending samples are also reported on shutdown. `count` and `delta` are per core and per slot. `sample_us` is the signal sample time and `mono_us` is the time of the later permission observation.
- `guest_perms` is the Horizon user permission mask (read 1, write 2, execute 4). `guest_state` and `guest_range` identify the memory block. `host_perms`, `host_range` and `host_map_offset` come from the containing `/proc/self/maps` entry. A busy or unavailable query gives `unknown`. Both permission observations occur outside the signal handler.
- `action` and `next_action` are 0 for unmapped, 1 for retry, and 2 for instruction emulation. Upstream can use 0 for rejected writes to read-only pages. The next result is in use when `next_checked=true`. A repeat-limit sample reports `path=repeat_limit`, `access=unchecked`, and `action=not_run` because that branch exits before the write decoder and page action. `resume_guest` and `return_pc` report the outcome of the selected handler, including any change to the saved PC.

### Read NCE control-flow faults

- The Android diagnostic build adds MK8D-only NSO probes for plain `RET/BR` and common LR restores. An unaligned branch target or LR value traps to the sampler, then executes the original branch or continues after the restore. The patcher reports probe counts and caps patch growth. Regular Android builds omit these probes.
- `nce_control_flow` samples guest thread 77. `branch` gives the original guest instruction PC and opcode, target register and value. `lr_restore` gives the instruction, LR value and source. For a stack restore, `reg=31` is SP and `slot` is the effective guest address. For register restores, `source=gpr` or `source=simd` identifies the register bank.
- `signal` gives the real host signal and NCE's classified reason. `halt` gives the reason bits returned by NCE and the guest entry PC for that run. The sampler emits up to one line per kind per second and retains the latest LR restore and the first event of each other kind. Correlate by `sample_us`, LR and guest thread. If no branch or restore probe fires, those instructions remain unobserved.

### Read the MK8D LR frame trace

- The NCE patcher matches the captured 20.15.0 epilogue at text offset `0xd9a74` and looks backward for its matching 0x60-byte prologue. `MK8D NCE frame sites` in the game log gives the selected offsets. If the epilogue matches without the prologue, the sampler can report an unpaired restore.
- `nce_lr_frame` pairs entry, save, and restore for guest thread 77 by `session` and `call`. Each line includes the respective SPs and LR addresses. `watch_mask` shows the NCE cores on which the hardware store watchpoint armed. `watch_errno` gives an error opening a watchpoint or continuing coverage.
- For an overlapping guest write, the signal handler records the writer PC, instruction, thread IDs, write range, and slot values before and after the store. The restore line retains the last observation. Aliased writes through host memory can fall outside the guest virtual-address watchpoint. The sampler emits up to one line per event per second.

## 1. Авторство Git (Commits & Authorship)
- Все коммиты и действия Git во ВСЕХ существующих и будущих проектах ВСЕГДА должны совершаться от имени **ReiKatari**:
  - `user.name`: `ReiKatari`
  - `user.email`: `45316432+ReiKatari@users.noreply.github.com`
- Запрещено использовать имена `AI Assistant`, `bot@example.com`, дефолтные имена LLM-ассистентов или временные аккаунты.

---

## 2. Стандарт оформления релизов GitHub (Release Body Guidelines)
При создании или обновлении релизов GitHub (`PATCH` / `POST` к GitHub Releases API) строго соблюдать следующую структуру:

### Правило 1: Запрет дублирования заголовка и префикса 'v'
- **Никогда не добавлять заголовок первого уровня `# H1` с названием проекта и версией в начало описания релиза**, так как GitHub отображает название и версию в заголовке страницы релиза автоматически.
- **Никогда не указывать букву `v` перед номером версии** (писать `4.8.8`, `Релиз 4.8.8`, а не `v4.8.8` или `Релиз v4.8.8`).

### Правило 2: Запрет подписей автора в релизах
- **Запрещено добавлять фразы вида `Собрано и опубликовано автором...` в конце или теле релиза**.

### Правило 3: Структура описания релиза
```markdown
> 💡 **Релиз {version}** - *{Краткое описание назначения утилиты/проекта}*

---

### 🚀 Ключевые изменения и улучшения
- 🌟 **[Компонент / Функция]**: [Описание ключевого изменения]
- 🌟 **[Компонент / Функция]**: [Описание ключевого изменения]

<details>
<summary><b>📋 Полный список изменений (нажмите, чтобы развернуть)</b></summary>

- 🔹 **[Пункт 1]**: [Детальное описание]
- 🔹 **[Пункт 2]**: [Детальное описание]

</details>

<details>
<summary><b>🌐 English Changelog (click to expand)</b></summary>

- 🔸 [English notes if available]

</details>

<details>
<summary><b>📦 Файлы и вложения к релизу (нажмите, чтобы развернуть)</b></summary>

- 📁 **Прикреплённые файлы**: Исполняемые файлы, инсталляторы и архивы доступны в секции **Assets** ниже.
- 🛡️ **Контроль целостности**: Все бинарные файлы собраны из официального исходного кода и проверены перед публикацией.
- 💻 **Установка**: Скачайте соответствующий архив/инсталлятор из списка Assets и следуйте стандартным инструкциям.

</details>
```

### Правило 4: Форматирование Markdown внутри `<details>`
- Вокруг тегов `<summary>` и `</details>` обязательно оставлять пустые строки (двойной перенос строки), чтобы таблицы, списки и вложенный Markdown рендерились GitHub без сбоев разметки.
- Не разбивать существующие Markdown-таблицы и блоки кода на плоские списки.

---

## 3. Стандарт оформления документации README.md

### Правило 1: Заголовок первого уровня (H1)
- Главный заголовок **всегда центрируется**: `<h1 align="center">НАЗВАНИЕ ПРОЕКТА</h1>`.
- **Запрещено использовать иконки, эмодзи, логотипы и дефисы с уточнениями в H1**.

### Правило 2: Оформление разделов и формулировки
- Все заголовки второго уровня оформляются жирным шрифтом: `## **Название раздела**`.
- **Запрещено использовать фразы вида «Доработан ReiKatari»**.
- Если проект является форком, **обязательно чётко указывать базовый эмулятор / утилиту** (например, форк эмулятора Nintendo Switch **Eden**, на базе **Citron** и **Yuzu**; форк эмулятора **MelonDS** и **DeSmuME**; графическая оболочка **CHDMan** от команды **MAME** и т.д.).
- **Запрещено добавлять блоки «Безопасность и цифровые подписи» и «Авторы и лицензия»**.
- **Запрещено выводить дерево структуры директорий репозитория**.
- В разделе **Благодарности** приводить исчерпывающий список всех авторов, команд и библиотек **строго без URL-ссылок**.
- В инструкциях по установке указывать реальные имена файлов: `<Имя>_<версия>.apk`, `<Имя>_<версия>_LEGACY.apk`, `<Имя>_<версия>.zip`, `<Имя>_<версия>_Setup.exe`.

---

## 4. Стандарты архитектуры приложений, инсталляторов, иконок и запуска

### Правило 1: Единственный экземпляр приложения (Single Instance Mode)
- **Программа может запускаться только в одном экземпляре**:
  - Использовать системный `Mutex` (например, `Global\STORM_<PROJECT_NAME>_SingleInstanceMutex`) или `EventWaitHandle` для контроля уникальности процесса.
  - При попытке повторного запуска: существующее главное окно активируется и выводится на передний план (`SetForegroundWindow` / `Activate`), а пользователю отображается стилизованное под активную тему уведомление / сообщение о том, что экземпляр программы уже запущен.

### Правило 2: Собственная уникальная иконка (Эталон: `E:\STORM GAME SYSTEM`)
- **Каждой программе генерируется СОБСТВЕННАЯ уникальная иконка в едином стиле экосистемы STORM SOFT**:
  - Иконка генерируется в ультра-высоком качестве и компилируется в мультислойный `AppIcon.ico` (набор разрешений: 256x256, 128x128, 64x64, 48x48, 32x32, 16x16) через инструмент конвертации `IcoTool`.
  - Иконка внедряется во все компоненты приложения: свойства проекта `.csproj` (`<ApplicationIcon>AppIcon.ico</ApplicationIcon>`), окна WPF / UI (`Icon="Assets/AppIcon.ico"`), инсталлятор `StormInstaller`, манифест `app.manifest` и панель задач Windows.

### Правило 3: Стандарт каталога установки инсталлятора (Setup Directory)
- **Установка строго в папку с названием программы БЕЗ указания версии**:
  - Целевой каталог установки инсталлятора `StormInstaller` / Setup должен формироваться **исключительно по названию программы** без добавления номера версии, даты или суффиксов.
  - *Пример правильного пути:* `%LOCALAPPDATA%\Programs\STORM YANDEX MUSIC DOWNLOADER` или `%ProgramFiles%\STORM YANDEX MUSIC DOWNLOADER`.
  - *Пример ошибочного пути:* `STORM YANDEX MUSIC DOWNLOADER 1.0.1`, `STORM YANDEX MUSIC DOWNLOADER v1.0.1`.
  - Это обеспечивает бесшовное обновление поверх существующей версии, гарантирует сохранность путей к исполняемым файлам, ярлыкам меню «Пуск» и записям реестра.

### Правило 4: Эталонный единый установщик `STORM CONNECT` (1-в-1) и поведение кнопок (StormInstaller UI and Lifecycle)
- **Обязательный эталон установщика 1-в-1**: все установщики экосистемы STORM копируются 1-в-1 с **`F:\STORM CONNECT\installer\StormInstaller`** (`Program.cs`, `StormInstaller.csproj` на `net10.0-windows`, `app.manifest`, 12 встроенных шрифтов `Assets/fonts/ttf/*.ttf`; синхронный шаблон: `F:\STORM ALL PROJECTS\templates\StormInstaller_Program_Template.cs`):
  - Окно `840x580` (`+ extraH` при дополнительных опциях строго в 1 колонку под 5 базовыми), 9 тем / 13 акцентов / 11 встроенных шрифтов (`Century Gothic` по умолчанию), 16 языков по алфавиту на родном языке с языком ОС по умолчанию и RTL (`ar`/`ur`), симметричная сетка `2x2` `StormComboBox` с hover-превью.
  - Иконка программы в левой части шапки `(20, 18)` `54x54` без рамок и фонов, `lblTitle` без версии, `lblSubtitle` с чистой версией без `v`, непрозрачный `bodyPanel` (`ResolveOpaqueBackColor`), скругленное поле `StormTextBox` (`656x32`, `radius = 9`), 60 FPS `StormProgressBar` с `lblPercent`, без сырых эмодзи и без длинных тире (`-`).
  - В логике установки: `RunNetsh`, предварительная очистка старых правил Брандмауэра в `AddFirewallRules`, `LegacyUninstallSubKey`, очистка устаревших ярлыков меню «Пуск», тихий режим `/S`, `--uninstall`.
- **Логика работы кнопок и завершения установки**:
  - **Старт процесса установки**: при нажатии кнопки «Установить» она немедленно блокируется (`Enabled = false`), а кнопка «Отмена» **остаётся активной** (`Enabled = true`), позволяя пользователю прервать операцию.
  - **Завершение процесса установки (100%)**: по достижении 100% прогресса кнопка «Отмена» блокируется (`Enabled = false`), `btnInstall` переходит в кнопку «Готово», а при отмеченной опции автозапуска программа запускается и установщик автоматически закрывается.

---

## 5. Стандарты интерфейса (UI/UX), типографики и элементов управления

### Правило 1: Типографика, союзы и регистр (Sentence Case)
- **Строгий запрет символа `&` вместо союза «и»**:
  - Всегда писать союз «и» словом (в русском языке) или «and» (в английском). Запрещено использовать `&` в заголовках, пунктах меню, кнопках, вкладках, названиях разделов, карточках и документации.
- **Регистр текста (Sentence case)**:
  - В названиях разделов, вкладок, кнопок, подсказок, списков и настроек с заглавной буквы пишется **только первое слово** (за исключением аббревиатур и имен собственных).
  - Запрещён англоязычный Title Case (когда каждое слово пишется с заглавной буквы).
  - *Пример правильного написания:* `Галерея и история`, `Настройки и обновления`, `Службы и процессы`, `Диски и SMART накопители`.
  - *Пример ошибочного написания:* `Галерея & История`, `Галерея И История`, `Настройки & Обновления`.

### Правило 2: Единый формат даты и времени
- **Дата**: строго в формате `dd.MM.yyyy` (например: `01.09.2026`).
- **Время**: строго в 24-часовом формате `hh:mm` / `HH:mm` (например: `15:30`, `09:05`).

### Правило 3: Единая система визуальных тем оформления
- Во всех проектах с графическим интерфейсом должна поддерживаться единая стандартизированная палитра и логика тем оформления (8 эталонных стилей):
  1. **STORM DARK** - Тёмный кибер (основной тёмный фон, сланцевые тона, акцент Cyan `#00D2FF`).
  2. **STORM NIGHT** - Чёрный OLED (глубокий чёрный фон `#0A0B10`, чистый неоновый акцент `#00F0FF`).
  3. **STORM DAY** - Светлая тема (контрастный чистый светлый фон, акцент `#0284C7`).
  4. **STORM MIDNIGHT** - Аметистовая ночь (тёмно-фиолетовый фон `#15112B`, фиолетовый акцент `#A855F7`).
  5. **STORM MATRIX** - Матричный зелёный (кибер-зелёный неоновый акцент `#00FF66` на тёмно-изумрудном фоне).
  6. **STORM CYBERPUNK** - Неон Найт-Сити (ярко-розовый неоновый акцент `#FF007F` на ультрафиолетовом фоне).
  7. **STORM FANTASY** - Королевское золото (благородный золотой акцент `#F59E0B` на глубоком ночном фоне).
  8. **STORM WARHAMMER 40K** - Имперская готика (готическое золото `#D4AF37` на тёмно-титановом фоне).
- **Единая логика выбора и управления**:
  - Карточки выбора тем с цветовым маркером-индикатором, названием темы и описанием палитры.
  - Мгновенное динамическое переключение на лету через ResourceDictionary / ThemeManager без перезапуска программы.
  - Автоматическое сохранение выбранной темы в `%APPDATA%/<ProjectName>/settings.json` и применение при старте.

### Правило 4: Объёмное 3D-оформление элементов интерфейса (Эталон: `E:\STORM SYSTEM OPTIMIZER`)
- Все интерактивные элементы управления (кнопки, поля ввода, карточки, переключатели, чекбоксы, ползунки) должны иметь выразительный **объёмный (3D / Elevated / Volumetric)** дизайн:
  - **Кнопки (Buttons)**:
    - Мягкие реалистичные тени `DropShadowEffect` (`Direction=270`, радиус размытия `8-12px`, глубина `2-3.5px`, прозрачность `0.35-0.5`).
    - Тактильная физика нажатия (Tactile Press): плавное смещение по оси Y при наведении (`TranslateTransform Y="-1"`) и вдавливание при клике (`TranslateTransform Y="1.5"` + `Scale 0.98` с уменьшением тени).
    - Градиентные неоновые кнопки ключевых действий (`StormHeroButton` с акцентным свечением).
  - **Поля ввода (Inputs / TextBoxes)**:
    - Объёмный контур с акцентной подсветкой при фокусе, яркий цветной курсор (`CaretBrush`), полупрозрачное выделение и закругление углов (`CornerRadius="6-8"`).
  - **Чекбоксы (CheckBoxes)**:
    - **Сплошной квадрат со скруглением (`CornerRadius="4"`) с акцентной неоновой заливкой при включении и БЕЗ устаревших галочек**.
  - **Ползунки (Sliders)**:
    - Объёмный стилизованный трек с подложкой и светящийся `Thumb` с акцентным неоновым кольцом и тенью `DropShadowEffect`.
  - **Карточки и панели (Cards & Containers)**:
    - Полупрозрачный градиентный фон (`StormCardGradient`), тонкая акцентная рамка (`CardBorderBrush`) и визуальный эффект парения над основным фоном.

---

## 6. Стандарты локализации и мультиязычности (100% Full Localization)
- **100% локализация интерфейса**:
  - Весь пользовательский интерфейс, диалоги, сообщения об ошибках, подсказки (ToolTips), статусы и логирование должны быть полностью локализованы. Полный запрет непереведённого или хардкодного текста.
- **Поддержка 6 основных языков**:
  1. 🇷🇺 **Русский (Russian)**
  2. 🇬🇧 **Английский (English)**
  3. 🇩🇪 **Немецкий (German)**
  4. 🇫🇷 **Французский (French)**
  5. 🇨🇳 **Китайский (Chinese)**
  6. 🇯🇵 **Японский (Japanese)**
- **Динамическое переключение**:
  - Мгновенное переключение языка на лету через выпадающий список или карточки в меню настроек без необходимости перезапуска программы.
  - Автоматическое сохранение выбранного языка в `%APPDATA%/<ProjectName>/settings.json` и восстановление при старте.

---

## 7. Автоматическая поддержка будущих проектов
- При создании любого нового проекта или клонировании репозитория в рабочую область:
  1. Автоматически устанавливается имя и email автора: `ReiKatari <45316432+ReiKatari@users.noreply.github.com>`.
  2. Разворачивается каталог `.agents/skills/` с полным набором навыков (`skill-doctor`, `storm-rejudge`, `storm-codebase-intel`, `storm-model-liberator`, `storm-release-manager`, `storm-readme-auditor`, `storm-repo-hygiene`).
  3. Копируется файл `AGENTS.md` и `.agents/rules/release_and_git_guidelines.md`.
  4. Применяется защитный `.gitignore` (исключение секретов, токенов, сборок и дампов).
