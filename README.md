# Wii U Transfer Tools

<p align="center">
  <a href="README.md"><img src="https://img.shields.io/badge/Language-English-00AEEF?style=for-the-badge" alt="English"></a>
  &nbsp;
  <a href="README_ES.md"><img src="https://img.shields.io/badge/Idioma-Espa%C3%B1ol-1F2937?style=for-the-badge" alt="Español"></a>
  &nbsp;
  <a href="https://github.com/supermafari007/WiiU-Transfer-Tools/releases/latest"><img src="https://img.shields.io/badge/Version-v2.0.6-17A95B?style=for-the-badge" alt="v2.0.6"></a>
  &nbsp;
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-3B82F6?style=for-the-badge" alt="GPLv3 License"></a>
</p>

<p align="center">
  <img src="Imagenes/3_WiiU_Transfer_Tools_logo.png" alt="Wii U Transfer Tools" width="400">
</p>

<p align="center">
  <b>Install Wii U WUP games, homebrew, 3DS ports, updates &amp; DLC on Aroma with zero SD card space required</b><br>
  Directly from a <b>USB Drive</b> (<code>exFAT</code>, <code>FAT32</code>, <code>NTFS</code>, <code>FAT</code>), <b>Android</b> (Direct USB AOA or Wi-Fi), <b>Windows PC</b> (Wi-Fi / LAN), or <b>SD Card</b>.<br>
  <sub>Developed by <b>El Diuca</b> &bull; Autonomous English / Spanish UI &bull; Strict Anti-Brick Protection</sub>
</p>

---

## Preview (Ver. 2.0.6)

| Wii U Console — 4-Mode Home Screen | Wii U Console — Mode Workspace (`USB` / `SD` / `Android` / `Network`) |
|:---:|:---:|
| ![Wii U Transfer Tools Home Screen v2.0.6](Imagenes/1_WiiU_Transfer_Tools_consola.png) | ![Wii U Transfer Tools Mode Workspace v2.0.6](Imagenes/7_WiiU_Transfer_Tools_USB.png) |

| Windows PC App (`.EXE` Standalone Installer) | Android 9–16 App (Direct USB AOA & Wi-Fi) |
|:---:|:---:|
| ![Wii U Transfer Tools PC App](Imagenes/2_WiiU_Transfer_Tools_PC.png) | ![Wii U Transfer Tools Android App](Imagenes/6_WiiU_Transfer_Tools_Android_MTP.png) |

---

## Download (Version 2.0.6)

| Platform | File | Description |
| :--- | :--- | :--- |
| **All-in-One Pack** | **[WiiU_Transfer_Tools_Pack_Completo_v2.0.6.zip](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.6/WiiU_Transfer_Tools_Pack_Completo_v2.0.6.zip)** | Ready-to-copy SD folder (`wiiu/apps/` + Aroma plugin), PC Setup `.exe`, Android `.apk`, and EN/ES guide. |
| **Wii U (Aroma)** | **[WiiU_Transfer.wuhb](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.6/WiiU_Transfer.wuhb)** | Main console app. Copy to `SD:/wiiu/apps/WiiU_Transfer.wuhb`. |
| **Aroma Auto-Updater** *(Recommended)* | **[WiiU_Transfer_Updater.wps](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.6/WiiU_Transfer_Updater.wps)** | Background Aroma plugin. Copy to `SD:/wiiu/environments/aroma/plugins/`. Checks GitHub on Wii U Menu boot and applies staged updates automatically. |
| **Windows PC (10 / 11)** | **[WiiU_Transfer_Tools_Setup_v2.0.6.exe](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.6/WiiU_Transfer_Tools_Setup_v2.0.6.exe)** | Standalone installer with built-in uninstaller and live transfer progress. |
| **Android (9 to 16)** | **[WiiU_Transfer_Tools_Android.apk](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.6/WiiU_Transfer_Tools_Android.apk)** | Direct USB AOA (no USB Debugging needed) & Wi-Fi server. Compatible with Android 16 (Honor, Xiaomi, Samsung, Motorola). |

---

## Key Features

* **4 Dedicated Modes from a Clean Home Screen:**
  * **SD Mode:** Installs WUP folders directly from `SD:/install/` to USB Storage or Console NAND (just like WUP Installer GX2).
  * **USB Mode:** Reads USB flash drives & external drives formatted in **`exFAT`, `FAT32`, `NTFS`, or `FAT`** (MBR & GPT) with **real-time Hot-Plug & Hot-Unplug** detection — no FAT32 formatting or 4 GB file limit.
  * **Android Mode (AOA — *Android Open Accessory*):** Direct high-speed USB cable transfers from Android 9–16 **without enabling USB Debugging**, with automatic Hot-Plug & Hot-Unplug detection.
  * **Network Mode:** High-speed Wi-Fi / USB LAN Ethernet transfers from Windows PC or Android, with automatic UDP discovery and an **on-screen Manual IP keypad (`[X]`)** for routers that block UDP broadcasts.
* **Zero SD Space Required:** Streams games directly to Wii U USB Storage or Console NAND via Mocha FSA (with optional temporary SD cache via `[L / R]`). Supports large titles (~25 GB+) and multi-game queues.
* **Autonomous Bilingual Support (English / Spanish):** Automatically matches your Wii U, Windows, or Android system language (Spanish systems launch in Spanish; English and all other locales launch in English), plus a subtle **`EN | es`** toggle (`[L-Stick]` or touch on Wii U).

---

## Safety & Anti-Brick Protection

Wii U Transfer Tools protects your console from accidentally replacing or modifying **Wii U / vWii system apps and system components**:

* Before every installation across all 4 modes, the console app inspects both **system tickets (`title.tik`)** and **`title.tmd`** (supporting RSA-4096, RSA-2048, and ECDSA headers).
* **Blocked System Titles ONLY:**
  * `0x00050010` — Wii U System Applications (Wii U Menu, System Settings, Mii Maker, etc.)
  * `0x0005001B` — Wii U System Data Archives
  * `0x00050030` — Wii U System Applets
  * `0x00050001` / `0x00000001` — IOSU / OSv / vWii Firmware & System Modules
* **Everything Else Installs Freely (NAND & USB):** Retail & eShop games, game updates, DLC, homebrew apps, forwarders, 3DS ports, Virtual Console, and demos install normally with zero restrictions. The app never touches `/vol/system`, `/vol/storage_slc01`, or `/vol/storage_mlc01/sys/`.

---

## Quick Start

1. **Wii U (Aroma):**
   * Copy `WiiU_Transfer.wuhb` to `SD:/wiiu/apps/WiiU_Transfer.wuhb`.
   * *(Optional recommended)* Copy `WiiU_Transfer_Updater.wps` to `SD:/wiiu/environments/aroma/plugins/WiiU_Transfer_Updater.wps`.
2. **Launch Wii U Transfer Tools** from the Wii U Menu and pick one of the 4 modes (**SD**, **USB**, **Android**, or **Network**). Games are detected automatically as soon as you enter a mode.
3. **Controls:**
   * `[D-Pad]` Navigate &nbsp;|&nbsp; `[- / ZL]` Mark multiple games &nbsp;|&nbsp; `[Left / Right]` USB Storage / Console NAND
   * `[A]` Open / Install &nbsp;|&nbsp; `[B]` Change Mode / Cancel &nbsp;|&nbsp; `[Y]` Refresh &nbsp;|&nbsp; `[X]` Manual IP (Network Mode)
   * `[L-Stick]` Switch Language (`EN / ES`) &nbsp;|&nbsp; `[R-Stick]` Music ON / OFF &nbsp;|&nbsp; `[+]` Exit

---

## Repository Structure

* **`Wii U/`** — Compiled [WiiU_Transfer.wuhb](<Wii U/WiiU_Transfer.wuhb>), Aroma plugin [WiiU_Transfer_Updater.wps](<Wii U/WiiU_Transfer_Updater.wps>), and C++17 source code (`frontend/` & `aroma_updater_plugin/`).
* **`PC/`** — Windows GUI ([wiiu_transfer_gui.py](PC/wiiu_transfer_gui.py)), NFSA TCP/UDP server ([transfer_server.py](PC/transfer_server.py)), and standalone setup wizard ([Instalar_WiiU_Transfer_Tools.py](PC/Instalar_WiiU_Transfer_Tools.py)).
* **`Android/`** — Native Android 9–16 app ([WiiU_Transfer_Tools_Android.apk](Android/WiiU_Transfer_Tools_Android.apk)) and Java source (`MainActivity.java`, `UsbAoaServer.java`, `NfsaTransferServer.java`).
* **`version.json`** — Remote release manifest queried by the Aroma plugin, Android app, and PC app.

---

## Credits & Acknowledgements

Wii U Transfer Tools stands on the shoulders of the amazing Wii U homebrew & open-source community. Special thanks to:

* **[devkitPro](https://devkitpro.org/) & [WUT (Wii U Toolchain)](https://github.com/devkitPro/wut)** — `devkitPPC`, `wut`, `elf2rpl`, `wuhbtool`, and Wii U portlibs (`libcurl`, `mbedTLS`, `Brotli`, `zlib`).
* **[Aroma](https://aroma.foryour.cafe/), [MochaPayload](https://github.com/wiiu-env/MochaPayload) & [WiiUPluginSystem (WUPS)](https://github.com/wiiu-env/WiiUPluginSystem)** by **Maschell** and the **wiiu-env** team — enabling modern `.wuhb` execution, FSA unlocking for zero-SD streaming, and background `.wps` plugins.
* **[WUP Installer GX2](https://github.com/wiiu-env/WUP_Installer_GX2)** *(Crediar, Yardape8000, DJPlace, Fangal-Airbag & Aroma maintainers)* — inspiration for the classic `SD:/install/` WUP installation workflow.
* **[Python](https://www.python.org/), [Pillow](https://python-pillow.org/), [PyInstaller](https://pyinstaller.org/) & [Android Open Accessory (AOA)](https://source.android.com/docs/core/interaction/accessories/protocol)** — powering the Windows PC companion app and plug-and-play Android USB channel.

---

## License

This project is free open-source software licensed under the **GNU General Public License v3.0 (GPLv3)**. See [LICENSE](LICENSE) for details.
