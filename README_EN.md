> [!WARNING]
> **This is an unofficial third-party fork of [FCL-Team/FoldCraftLauncher](https://github.com/FCL-Team/FoldCraftLauncher)**, with no affiliation, partnership or endorsement from FCL-Team, and it does not represent the official project. Build artifacts are provided "as is", **use at your own risk**.

### About this fork

- **Where the changes live**: all on the [`adapt/gpu-compat`](https://github.com/3d5028/FoldCraftLauncher/commits/adapt/gpu-compat) branch (updated along with upstream syncing); `main` mirrors upstream and additionally carries only the fork CI workflows.
- **Main changes**
  - Adds the Vulkan `push_descriptor` and descriptor `divisor` capabilities missing from MediaTek Dimensity 9200+ (Mali-G715-Immortalis) drivers (`vkshim.c`, a series of commits starting from [`0f1de399`](https://github.com/3d5028/FoldCraftLauncher/commit/0f1de399)): batched generational reclamation of shadow descriptor sets and a single-lock fast path for push calls ([`d291bb59`](https://github.com/3d5028/FoldCraftLauncher/commit/d291bb59)); fixes acceptance of half-written `options.txt` snapshots; pre-release (`fordebug`) native code is compiled with `-O3`;
  - Removes the Quark cloud-drive promotional popup on launch — [`17389130`](https://github.com/3d5028/FoldCraftLauncher/commit/17389130).
- **Microsoft account sign-in**: when no own `OAUTH_API_KEY` is configured, this build falls back to the MSA client_id published by Mojang's official launcher (`00000000402B5328`, with the legacy `login.live.com` endpoints). That ID does not belong to this fork; using it is an informal practice the community has relied on for years without Microsoft's official blessing, and Microsoft may tighten it so that it stops working at any time — if that happens, register your own Azure app and put the client_id into `OAUTH_API_KEY` or `oauth.api.key` in `local.properties`. The risk is on you.
- **Package names & signing**: stable `com.tungsten.fcl.fork`, pre-release `com.tungsten.fcl.fork.debug`; both can coexist with the official `com.tungsten.fcl`, but this fork uses its own signing certificate (private key only in CI secrets, never committed), so the builds cannot be installed over each other.
- **CI**: a successful branch build publishes a `1.3.5.x-<short-sha>` pre-release; a tag build publishes a stable release (APKs included).
- **Reporting issues**: fork-caused problems go to [this repository's issues](https://github.com/3d5028/FoldCraftLauncher/issues); problems with official upstream features go to the [upstream repository](https://github.com/FCL-Team/FoldCraftLauncher/issues). Please do not report fork-specific problems upstream.

<details>
<summary>More disclaimers: no warranty · AI involvement · trademarks · maintenance · credits & license</summary>

- **No warranty**: this repository and its build artifacts are provided "as is", without warranty of any kind, express or implied (including but not limited to availability, stability, or data integrity). Use at your own risk; evaluate the risks yourself and back up your data.
- **AI involvement**: some changes in this fork were made with the assistance of an AI assistant (marked `[AI-Assisted]` in commit messages) and reviewed by the maintainer before being committed. AI-assisted code may still contain defects — use at your own discretion.
- **Not the official project**: not affiliated with Mojang Studios / Microsoft; Minecraft is a trademark of Mojang Studios; the upstream project and its contributors are not responsible for any changes made in this fork; builds from this fork are not compatible with official builds.
- **Third-party dependency of Microsoft sign-in**: Microsoft has never offered an official channel for third-party launchers; the client_id this fork falls back to belongs to Mojang's official launcher (an informal practice the community has used for years). If Microsoft changes its policy and Microsoft sign-in stops working, this fork can only try to adapt — no fix timeline is promised, and no responsibility is taken for any consequences.
- **Maintenance frequency**: maintained by an individual in their spare time; updates, upstream syncing, bug fixes and releases are **not guaranteed**.
- **Acknowledgements**: thanks to the developers and contributors of [FCL-Team/FoldCraftLauncher](https://github.com/FCL-Team/FoldCraftLauncher), [HMCL](https://github.com/HMCL-dev/HMCL) and [PojavLauncher](https://github.com/PojavLauncherTeam/PojavLauncher). All upstream code remains copyright of its original authors.
- **License**: same as upstream — [GPL-3.0](./LICENSE).

</details>

---

<div align="center">
    <img width="75" src="/FCL/src/main/res/drawable/img_app.png"></img>
</div>

<h1 align="center">Fold Craft Launcher</h1>

<div align="center">

[![Android CI](https://github.com/FCL-Team/FoldCraftLauncher/actions/workflows/build.yml/badge.svg)](https://github.com/FCL-Team/FoldCraftLauncher/actions/workflows/build.yml)
![Downloads](https://img.shields.io/github/downloads/FCL-Team/FoldCraftLauncher/total?style=flat-square&color=f18cb9)
![Release](https://img.shields.io/github/v/release/FCL-Team/FoldCraftLauncher?style=flat-square&color=f18cb9)

[![Discord](https://img.shields.io/badge/Discord-red?logo=discord&logoColor=white)](https://discord.gg/ffhvuXTwyV)
[![QQ](https://img.shields.io/badge/QQ-green)](http://qm.qq.com/cgi-bin/qm/qr?_wv=1027&k=LwxydGEvBZJnn09sXOjkQo9tuuLcYwx5&authKey=seyY5pPUCIHMWS5FqVryq926T0G2GarSXetpxxV9DJxBVt%2FPcg1vxN%2F%2FXpsCowyk&noverify=0&group_code=762054349)
[![Sponsor](https://img.shields.io/badge/sponsor-blue?logo=GitHub-Sponsors)](https://afdian.com/@tungs)

</div>

🌍 **Language**  
[简体中文](./README.md) | English | [Русский язык](./README_RU.md)

> ✨ **Project Introduction**  
> 「Fold Craft Launcher」 is a Minecraft: Java Edition launcher for Android platforms developed by the FCL Team. Built upon the core functionalities of [HMCL](https://github.com/HMCL-dev/HMCL) and using the [Amethyst-Android](https://github.com/AngelAuraMC/Amethyst-Android) backend, it enables users to enjoy Java Edition MC on mobile devices, supporting mod loading and operation across all versions.

---

## 🚀 Core Features

✅ **Full Version Support**  
- Native support for all Minecraft versions (including latest snapshots)
- Mod loader support: Forge/NeoForge/LiteLoader/OptiFine/Fabric/Quilt/Cleanroom...

⚙️ **Key Highlights**  
- Built-in multi-version Java runtimes (Java 8/17/21/25) with custom Java import support
- Virtual mouse and customizable key mapping
- FCL↔ZalithLauncher2 control layout conversion, importing a ZL2 layout converts it automatically
- Shaders support (requires VirGL/Zink/MG renderers)
- Dynamic resource management (mods/modpacks/textures/shaders/saves)
- Personalized theme customization (background/color schemes)
- Supports [renderer pluginization](https://github.com/ShirosakiMio/FCLRendererPlugin)

---

## 🎮 Screenshots

<div align="center">
  <img src="/.github/images/ui_main_light.jpg" width="30%" alt="Light Theme">
  <img src="/.github/images/ui_main_dark.jpg" width="30%" alt="Dark Theme">
  <img src="/.github/images/game.jpg" width="30%" alt="Gameplay Preview">
</div>

---

## 📜 License

This project is licensed under **[GPL-3.0 License](https://www.gnu.org/licenses/gpl-3.0.html)**

---

## 🌍 Translation

We'd love your help with translations! The project's localization is managed on [Weblate](https://hosted.weblate.org/projects/foldcraftlauncher/) — no tools needed, just translate in your browser.

---

## 🤝 Contributions & Acknowledgements
### Contributors Wall
<a href="https://github.com/FCL-Team/FoldCraftLauncher/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=FCL-Team/FoldCraftLauncher" />
</a>

### Related Projects
- [HMCL](https://github.com/HMCL-dev/HMCL): source of core functionality (fclcore ported from `org.jackhuang.hmcl`)
- [Boat and related projects](https://github.com/AOF-Dev/Boat)
- [Amethyst-Android](https://github.com/AngelAuraMC/Amethyst-Android) (PojavLauncher's Android fork): JVM launching and rendering backend
- [authlib-injector](https://github.com/yushijinhun/authlib-injector)
- [EasyTier](https://github.com/EasyTier/EasyTier): underlying mesh networking for LAN play
- [Terracotta](https://github.com/burningtnt/Terracotta): LAN play solution based on EasyTier (Terracotta module JNI wrapper)
- [TouchController](https://github.com/TouchController/TouchController): touch controller dependency
- [NG-GL4ES](https://github.com/ShirosakiMio/NG-GL4ES): gl4es fork renderer
- [FCLRendererPlugin](https://github.com/ShirosakiMio/FCLRendererPlugin): renderer plugin extension
- [FCLDriverPlugin](https://github.com/FCL-Team/FCLDriverPlugin): driver (Turnip etc.) plugin extension

### Dependencies

This launcher uses the following open source libraries:

| Library | Copyright | License | Official Link |
|---|---|---|---|
| Amethyst-Android (Android fork of PojavLauncher) | AngelAuraMC | GPL-3.0 | https://github.com/AngelAuraMC/Amethyst-Android |
| AndroidX (appcompat / constraintlayout / core-ktx / core-splashscreen / datastore / lifecycle / material / palette / recyclerview / viewpager2 / room) | The Android Open Source Project | Apache-2.0 | https://developer.android.com/jetpack |
| ANGLE | The ANGLE Project Authors | BSD-3-Clause | https://chromium.googlesource.com/angle/angle |
| Apache Commons (IO / Compress) | The Apache Software Foundation | Apache-2.0 | https://commons.apache.org/ |
| bhook (ByteHook, exit code trapping) | ByteDance | MIT | https://github.com/bytedance/bhook |
| Caciocavallo / cacio-tta (AWT support) | FCL-Team | GPL-2.0 + Classpath Exception | https://github.com/FCL-Team/caciocavallo17 |
| chardet (charset detection) | Glavo | MPL-1.1 / GPL-3.0 / LGPL-3.0 | https://github.com/Glavo/java-chardet |
| constant-pool-scanner | Jenkins community | CDDL-1.0 / GPL-2.0 | https://github.com/jenkinsci/constant-pool-scanner |
| control-converter (semantics baseline of the FCL↔ZL2 control layout converter) | NingZeStudio | MIT | https://github.com/anylyralabs/control-converter |
| discord-rpc | Discord Inc. | MIT | https://github.com/discord/discord-rpc |
| EasyTier (networking layer embedded in Terracotta) | EasyTier Authors | LGPL-3.0 | https://github.com/EasyTier/EasyTier |
| Gamepad Remapper | Mathias-Boulay | LGPL-3.0 | https://github.com/Mathias-Boulay/android_gamepad_remapper |
| Glide | Google Inc. | Apache-2.0 | https://github.com/bumptech/glide |
| Gson | Google Inc. | Apache-2.0 | https://github.com/google/gson |
| jelf | fornwall | MIT | https://github.com/fornwall/jelf |
| JNA (Java Native Access) | JNA contributors | Apache-2.0 / LGPL-2.1 | https://github.com/java-native-access/jna |
| jsoup | Jonathan Hedley | MIT | https://github.com/jhy/jsoup |
| junrar | junrar contributors | UnRAR freeware license | https://github.com/junrar/junrar |
| Kotlin (kotlin-stdlib / kotlinx-coroutines / kotlinx-serialization) | JetBrains s.r.o. | Apache-2.0 | https://github.com/JetBrains/kotlin |
| LWJGL 3 (official jars + Android source patches) | Lightweight Java Game Library Project | BSD-3-Clause | https://github.com/LWJGL/lwjgl3 |
| lz4-java | Glavo | Apache-2.0 | https://github.com/Glavo/lz4-java |
| Mesa 3D (OSMesa / Kopper-Zink) | The Mesa Authors | MIT | https://gitlab.freedesktop.org/mesa/mesa |
| MobileGlues | MobileGL-Dev | LGPL-2.1 | https://github.com/MobileGL-Dev/MobileGlues |
| NanoHTTPD | NanoHTTPD contributors | BSD-3-Clause | https://github.com/nanohttpd/nanohttpd |
| NG-GL4ES (gl4es fork renderer) | BZLZHH / ShirosakiMio | MIT | https://github.com/ShirosakiMio/NG-GL4ES |
| oboe | Google Inc. | Apache-2.0 | https://github.com/google/oboe |
| OpenAL Soft | Chris Robinson | LGPL-2.1 | https://github.com/kcat/openal-soft |
| OpenJDK (multi-arch runtimes, built and released by FCL-Team) | Oracle / OpenJDK contributors | GPL-2.0 + Classpath Exception | https://github.com/FCL-Team/Android-OpenJDK-Build |
| OpenNBT | Steveice10 (GeyserMC) | MIT | https://github.com/GeyserMC/OpenNBT |
| pffft (embedded in OpenAL Soft) | Julien Pommier | All rights reserved (ARR) | https://bitbucket.org/jpommier/pffft/src/master/ |
| SDL3 / SDL2 | Sam Lantinga | Zlib | https://github.com/libsdl-org/SDL |
| SimpleFPEWrapper | MobileGL-Dev | LGPL-3.0 | https://github.com/MobileGL-Dev/SimpleFPEWrapper |
| SPIRV-Cross (SPIR-V reflection/translation, natives aar) | Khronos Group | Apache-2.0 | https://github.com/KhronosGroup/SPIRV-Cross |
| Terracotta (JNI wrapper of the multiplayer module) | burningtnt | AGPL-3.0 | https://github.com/burningtnt/Terracotta |
| TouchController (touch controller proxy-client-android) | fifthlight | LGPL-3.0 | https://github.com/TouchController/TouchController |
| tomlj | tomlj contributors | Apache-2.0 | https://github.com/tomlj/tomlj |
| virglrenderer | The Virgl Project | MIT | https://gitlab.freedesktop.org/virgl/virglrenderer |
| XZ for Java | Lasse Collin | 0BSD | https://tukaani.org/xz/java.html |
| ZipFileSystem (port of OpenJDK zipfs) | OpenJDK contributors | GPL-2.0 + Classpath Exception | https://github.com/openjdk/jdk |
