<div align="center">
    <img width="75" src="/FCL/src/main/res/drawable/img_app.png"></img>
</div>

<h1 align="center">Fold Craft Launcher</h1>

<div align="center">

[![Android CI](https://github.com/FCL-Team/FoldCraftLauncher/actions/workflows/build.yml/badge.svg)](https://github.com/FCL-Team/FoldCraftLauncher/actions/workflows/build.yml)
![Загрузки](https://img.shields.io/github/downloads/FCL-Team/FoldCraftLauncher/total?style=flat-square&color=f18cb9)
![Релиз](https://img.shields.io/github/v/release/FCL-Team/FoldCraftLauncher?style=flat-square&color=f18cb9)

[![Discord](https://img.shields.io/badge/Discord-red?logo=discord&logoColor=white)](https://discord.gg/ffhvuXTwyV)
[![QQ](https://img.shields.io/badge/QQ-green)](http://qm.qq.com/cgi-bin/qm/qr?_wv=1027&k=LwxydGEvBZJnn09sXOjkQo9tuuLcYwx5&authKey=seyY5pPUCIHMWS5FqVryq926T0G2GarSXetpxxV9DJxBVt%2FPcg1vxN%2F%2FXpsCowyk&noverify=0&group_code=762054349)
[![Поддержать](https://img.shields.io/badge/sponsor-blue?logo=GitHub-Sponsors)](https://afdian.com/@tungs)

</div>

🌍 **Язык**
[简体中文](./README.md) | [English](./README_EN.md) | Русский

---

## ⚠️ Отказ от ответственности · Об этом форке

> **Этот репозиторий — неофициальный сторонний форк [FCL-Team/FoldCraftLauncher](https://github.com/FCL-Team/FoldCraftLauncher). Он не связан с командой FCL-Team, не одобрен и не авторизован ею, и не представляет официальный проект.**

- **Без гарантий**: этот репозиторий и его сборки предоставляются «как есть», без каких-либо явных или подразумеваемых гарантий (включая, но не ограничиваясь, доступностью, стабильностью и сохранностью данных). Используйте на свой страх и риск; самостоятельно оценивайте риски и делайте резервные копии данных.
- **Участие ИИ**: часть изменений в этом форке выполнена с помощью ИИ-ассистента (помечается `[AI-Assisted]` в commit-сообщениях) и проверена мейнтейнером перед коммитом. Код, написанный с помощью ИИ, может содержать ошибки — используйте на свой страх и риск.
- **Не является официальным проектом**: проект не связан с Mojang Studios / Microsoft; Minecraft — товарный знак Mojang Studios. Команда FCL-Team и её участники не несут ответственности за любые изменения в этом форке. Сборки этого форка несовместимы с официальными.
- **Куда сообщать о проблемах**: о проблемах официальных функций — в [основной репозиторий](https://github.com/FCL-Team/FoldCraftLauncher/issues); о проблемах, вызванных изменениями форка (адаптация для Mali, удаление рекламного окна и т. п.) — в [issues этого репозитория](https://github.com/3d5028/FoldCraftLauncher/issues). Пожалуйста, не сообщайте о проблемах форка в официальный репозиторий.
- **Частота обновлений**: форк поддерживается одним человеком в свободное время; обновления и исправления могут выходить очень редко. Синхронизация с upstream, исправления и релизы **не гарантируются**.
- **Кратко об изменениях относительно upstream**: все изменения находятся в ветке `adapt/mali-vulkan-shim` ([история коммитов](https://github.com/3d5028/FoldCraftLauncher/commits/adapt/mali-vulkan-shim)) и обновляются вместе с синхронизацией upstream; ветка `main` отслеживает upstream и дополнительно содержит только CI-воркфлоу форка (GitHub `workflow_run` учитывает только файлы воркфлоу в ветке по умолчанию, от чего зависит автопубликация предварительных релизов). Основные изменения сейчас:
  - Добавлены отсутствующие в драйверах MediaTek Dimensity 9200+ (Mali-G715-Immortalis) возможности Vulkan `push_descriptor` и `descriptor divisor` (`vkshim.c`) — серия коммитов, начиная с [`0f1de399`](https://github.com/3d5028/FoldCraftLauncher/commit/0f1de399), включая оптимизации (пакетная переработка теневых дескрипторных наборов по поколениям и быстрый путь push с одной блокировкой, [`d291bb59`](https://github.com/3d5028/FoldCraftLauncher/commit/d291bb59)) и исправление приёма недописанных снимков `options.txt`; нативные библиотеки предрелизных сборок (`fordebug`) компилируются с `-O3` (`CMakeLists.txt` добавляет оптимизацию для конфигурации Debug: debuggable-сборки по умолчанию используют `-O0`, что замедляло горячие пути на каждом кадре, включая vkshim);
  - Удалено рекламное окно Quark при запуске — [`17389130`](https://github.com/3d5028/FoldCraftLauncher/commit/17389130);
  - Имена пакетов и подпись: стабильная сборка использует `com.tungsten.fcl.fork`, предварительная — `com.tungsten.fcl.fork.debug`; обе могут устанавливаться вместе с официальной `com.tungsten.fcl`. Форк подписан собственным сертификатом (закрытый ключ не хранится в репозитории, а только в CI secrets), поэтому установить его поверх официальной сборки (или наоборот) нельзя;
  - CI: после успешной сборки ветки автоматически публикуется предварительный релиз `1.3.5.x-<short-sha>`; сборка по тегу публикует стабильный релиз (с APK).
- **Благодарности**: спасибо разработчикам и участникам [FCL-Team/FoldCraftLauncher](https://github.com/FCL-Team/FoldCraftLauncher), [HMCL](https://github.com/HMCL-dev/HMCL) и [PojavLauncher](https://github.com/PojavLauncherTeam/PojavLauncher). Права на код upstream принадлежат его авторам.
- **Лицензия**: как и в upstream — [GPL-3.0](./LICENSE).

---

## 📄 Оригинальный README проекта (без изменений)

> Ниже приведён оригинальный README проекта [FCL-Team/FoldCraftLauncher](https://github.com/FCL-Team/FoldCraftLauncher) без изменений. Слова «мы» и подобные относятся к upstream-проекту, а не к этому форку.

> 「Fold Craft Launcher」 — это лаунчер Minecraft: Java Edition для платформы Android, разрабатываемый командой FCL Team. Созданный на базе ключевых функций [HMCL](https://github.com/HMCL-dev/HMCL) и с интеграцией бэкенда [PojavLauncher](https://github.com/PojavLauncherTeam/PojavLauncher), он позволяет запускать Minecraft: Java Edition на мобильных устройствах, поддерживая загрузку и работу модов для всех версий игры.

---

## 🚀 Основные возможности

✅ **Поддержка всех версий**  
- Встроенная поддержка всех версий Minecraft (включая последние снапшоты)
- Поддержка загрузчиков модов: Forge/NeoForge/LiteLoader/OptiFine/Fabric/Quilt/Cleanroom...

⚙️ **Основные преимущества**  
- Встроенные среды выполнения Java разных версий (Java 8/17/21/25) с возможностью импорта пользовательских версий Java
- Виртуальная мышь и переназначение клавиш
- Конвертация раскладок управления между FCL и ZalithLauncher2, импорт раскладок ZL2 с автоматическим преобразованием
- Поддержка шейдеров (требуются рендереры VirGL/Zink/MG)
- Гибкое управление ресурсами (моды/модпаки/текстуры/шейдеры/сохранения)
- Настройка тем оформления (фон/цветовые схемы)
- Поддержка [плагинов рендеринга](https://github.com/ShirosakiMio/FCLRendererPlugin)

---

## 🎮 Скриншоты

<div align="center">
  <img src="/.github/images/ui_main_light.jpg" width="30%" alt="Светлая тема">
  <img src="/.github/images/ui_main_dark.jpg" width="30%" alt="Тёмная тема">
  <img src="/.github/images/game.jpg" width="30%" alt="Игровой процесс">
</div>

---

## 📜 Лицензия

Данный проект распространяется под **[лицензией GPL-3.0](https://www.gnu.org/licenses/gpl-3.0.html)**

---

## 🌍 Перевод

Присоединяйтесь к переводу проекта! Локализация управляется через [Weblate](https://hosted.weblate.org/projects/foldcraftlauncher/) — никаких инструментов не требуется, просто переводите в браузере.

---

## 🤝 Участие и благодарности
### Стена участников
<a href="https://github.com/FCL-Team/FoldCraftLauncher/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=FCL-Team/FoldCraftLauncher" />
</a>

### Связанные проекты
- [HMCL](https://github.com/HMCL-dev/HMCL)
- [Boat и связанные проекты](https://github.com/AOF-Dev/Boat)
- [PojavLauncher и связанные проекты](https://github.com/PojavLauncherTeam/PojavLauncher)
- [authlib-injector](https://github.com/yushijinhun/authlib-injector)

### Сторонние компоненты

В лаунчере используются следующие библиотеки с открытым исходным кодом:

| Библиотека | Правообладатель | Лицензия | Официальная ссылка |
|---|---|---|---|
| Amethyst-Android (Android-форк PojavLauncher) | AngelAuraMC | GPL-3.0 | https://github.com/AngelAuraMC/Amethyst-Android |
| AndroidX (appcompat / constraintlayout / core-ktx / core-splashscreen / datastore / lifecycle / material / palette / recyclerview / viewpager2 / room) | The Android Open Source Project | Apache-2.0 | https://developer.android.com/jetpack |
| ANGLE | The ANGLE Project Authors | BSD-3-Clause | https://chromium.googlesource.com/angle/angle |
| Apache Commons (IO / Compress) | The Apache Software Foundation | Apache-2.0 | https://commons.apache.org/ |
| bhook (ByteHook, перехват кодов выхода) | ByteDance | MIT | https://github.com/bytedance/bhook |
| Caciocavallo / cacio-tta (поддержка AWT) | FCL-Team | GPL-2.0 + Classpath Exception | https://github.com/FCL-Team/caciocavallo17 |
| chardet (определение кодировки) | Glavo | MPL-1.1 / GPL-3.0 / LGPL-3.0 | https://github.com/Glavo/java-chardet |
| constant-pool-scanner | Сообщество Jenkins | CDDL-1.0 / GPL-2.0 | https://github.com/jenkinsci/constant-pool-scanner |
| control-converter (семантическая основа конвертера раскладок управления FCL↔ZL2) | NingZeStudio | MIT | https://github.com/anylyralabs/control-converter |
| discord-rpc | Discord Inc. | MIT | https://github.com/discord/discord-rpc |
| EasyTier (сетевой слой, встроенный в Terracotta) | EasyTier Authors | LGPL-3.0 | https://github.com/EasyTier/EasyTier |
| Gamepad Remapper | Mathias-Boulay | LGPL-3.0 | https://github.com/Mathias-Boulay/android_gamepad_remapper |
| Glide | Google Inc. | Apache-2.0 | https://github.com/bumptech/glide |
| Gson | Google Inc. | Apache-2.0 | https://github.com/google/gson |
| jelf | fornwall | MIT | https://github.com/fornwall/jelf |
| JNA (Java Native Access) | JNA contributors | Apache-2.0 / LGPL-2.1 | https://github.com/java-native-access/jna |
| jsoup | Jonathan Hedley | MIT | https://github.com/jhy/jsoup |
| junrar | junrar contributors | UnRAR freeware license | https://github.com/junrar/junrar |
| Kotlin (kotlin-stdlib / kotlinx-coroutines / kotlinx-serialization) | JetBrains s.r.o. | Apache-2.0 | https://github.com/JetBrains/kotlin |
| LWJGL 3 (официальные jar + патчи исходников для Android) | Lightweight Java Game Library Project | BSD-3-Clause | https://github.com/LWJGL/lwjgl3 |
| lz4-java | Glavo | Apache-2.0 | https://github.com/Glavo/lz4-java |
| Mesa 3D (OSMesa / Kopper-Zink) | The Mesa Authors | MIT | https://gitlab.freedesktop.org/mesa/mesa |
| MobileGlues | MobileGL-Dev | LGPL-2.1 | https://github.com/MobileGL-Dev/MobileGlues |
| NanoHTTPD | NanoHTTPD contributors | BSD-3-Clause | https://github.com/nanohttpd/nanohttpd |
| NG-GL4ES (рендерер — форк gl4es) | BZLZHH / ShirosakiMio | MIT | https://github.com/ShirosakiMio/NG-GL4ES |
| oboe | Google Inc. | Apache-2.0 | https://github.com/google/oboe |
| OpenAL Soft | Chris Robinson | LGPL-2.1 | https://github.com/kcat/openal-soft |
| OpenJDK (мультиархитектурные среды выполнения, собираются и публикуются FCL-Team) | Oracle / OpenJDK contributors | GPL-2.0 + Classpath Exception | https://github.com/FCL-Team/Android-OpenJDK-Build |
| OpenNBT | Steveice10 (GeyserMC) | MIT | https://github.com/GeyserMC/OpenNBT |
| pffft (встроен в OpenAL Soft) | Julien Pommier | все права защищены (ARR) | https://bitbucket.org/jpommier/pffft/src/master/ |
| SDL3 / SDL2 | Sam Lantinga | Zlib | https://github.com/libsdl-org/SDL |
| SimpleFPEWrapper | MobileGL-Dev | LGPL-3.0 | https://github.com/MobileGL-Dev/SimpleFPEWrapper |
| SPIRV-Cross (рефлексия/трансляция SPIR-V, natives aar) | Khronos Group | Apache-2.0 | https://github.com/KhronosGroup/SPIRV-Cross |
| Terracotta (JNI-обёртка модуля многопользовательской игры) | burningtnt | AGPL-3.0 | https://github.com/burningtnt/Terracotta |
| TouchController (сенсорный контроллер proxy-client-android) | fifthlight | LGPL-3.0 | https://github.com/TouchController/TouchController |
| tomlj | tomlj contributors | Apache-2.0 | https://github.com/tomlj/tomlj |
| virglrenderer | The Virgl Project | MIT | https://gitlab.freedesktop.org/virgl/virglrenderer |
| XZ for Java | Lasse Collin | 0BSD | https://tukaani.org/xz/java.html |
| ZipFileSystem (порт OpenJDK zipfs) | OpenJDK contributors | GPL-2.0 + Classpath Exception | https://github.com/openjdk/jdk |
