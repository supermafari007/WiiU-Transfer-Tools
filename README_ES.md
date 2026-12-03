# Wii U Transfer Tools

<p align="center">
  <a href="README.md"><img src="https://img.shields.io/badge/Language-English-1F2937?style=for-the-badge" alt="English"></a>
  &nbsp;
  <a href="README_ES.md"><img src="https://img.shields.io/badge/Idioma-Espa%C3%B1ol-00AEEF?style=for-the-badge" alt="Español"></a>
  &nbsp;
  <a href="https://github.com/supermafari007/WiiU-Transfer-Tools/releases/latest"><img src="https://img.shields.io/badge/Versi%C3%B3n-v2.0.7-17A95B?style=for-the-badge" alt="v2.0.7"></a>
  &nbsp;
  <a href="LICENSE"><img src="https://img.shields.io/badge/Licencia-GPLv3-3B82F6?style=for-the-badge" alt="Licencia GPLv3"></a>
</p>

<p align="center">
  <img src="Imagenes/3_WiiU_Transfer_Tools_logo.png" alt="Wii U Transfer Tools" width="400">
</p>

<p align="center">
  <b>Instala juegos WUP, homebrew, ports de 3DS, updates y DLC en tu Wii U (Aroma) sin necesitar espacio en tu tarjeta SD</b><br>
  Directamente desde una <b>Memoria USB</b> (<code>exFAT</code>, <code>FAT32</code>, <code>NTFS</code>, <code>FAT</code>), <b>Android</b> (Cable USB directo AOA o Wi-Fi), <b>PC Windows</b> (Wi-Fi / LAN) o <b>Tarjeta SD</b>.<br>
  <sub>Desarrollado por <b>El Diuca</b> &bull; Interfaz bilingüe autónoma ES/EN &bull; Protección estricta anti-brick</sub>
</p>

---

## Así se ve Wii U Transfer Tools (Ver. 2.0.7)

| Consola Wii U — Pantalla Principal (4 Modos) | Consola Wii U — Interfaz de Modo (`USB` / `SD` / `Android` / `Red`) |
|:---:|:---:|
| ![Wii U Transfer Tools Pantalla Principal v2.0.7](Imagenes/1_WiiU_Transfer_Tools_consola_ES.png) | ![Wii U Transfer Tools Interfaz de Modo v2.0.7](Imagenes/7_WiiU_Transfer_Tools_Modo_ES.png) |

| Programa para PC Windows (Instalador `.EXE`) | App Android 9–16 (USB Directo AOA y Wi-Fi) |
|:---:|:---:|
| ![Programa de Wii U Transfer Tools para PC](Imagenes/2_WiiU_Transfer_Tools_PC_ES.png) | ![App Android Wii U Transfer Tools](Imagenes/6_WiiU_Transfer_Tools_Android_MTP.png) |

---

## Descargar (Versión 2.0.7)

| Plataforma | Archivo | Descripción |
| :--- | :--- | :--- |
| **Pack Completo Todo-en-Uno** | **[WiiU_Transfer_Tools_Pack_Completo_v2.0.7.zip](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.7/WiiU_Transfer_Tools_Pack_Completo_v2.0.7.zip)** | Estructura lista para copiar a la SD (`wiiu/apps/` + plugin Aroma), instalador PC `.exe`, `.apk` de Android e instructivo ES/EN. |
| **Wii U (Aroma)** | **[WiiU_Transfer.wuhb](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.7/WiiU_Transfer.wuhb)** | Aplicación principal para la consola. Copiar en `SD:/wiiu/apps/WiiU_Transfer.wuhb`. |
| **Plugin Auto-Actualizador Aroma** *(Recomendado)* | **[WiiU_Transfer_Updater.wps](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.7/WiiU_Transfer_Updater.wps)** | Plugin de fondo para Aroma. Copiar en `SD:/wiiu/environments/aroma/plugins/`. Comprueba GitHub al iniciar Aroma y aplica actualizaciones automáticamente. |
| **PC Windows (10 / 11)** | **[WiiU_Transfer_Tools_Setup_v2.0.7.exe](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.7/WiiU_Transfer_Tools_Setup_v2.0.7.exe)** | Instalador único con desinstalador integrado y progreso en vivo. |
| **Android (9 a 16)** | **[WiiU_Transfer_Tools_Android.apk](https://github.com/supermafari007/WiiU-Transfer-Tools/releases/download/v2.0.7/WiiU_Transfer_Tools_Android.apk)** | Conexión USB directa AOA (sin Depuración USB) y servidor Wi-Fi. Compatible con Android 16 (Honor, Xiaomi, Samsung, Motorola). |

---

## Características Principales

* **4 Modos independientes desde una Pantalla Principal clara:**
  * **Modo SD:** Instala carpetas WUP directamente desde `SD:/install/` a Disco USB o Memoria Consola (igual que WUP Installer GX2).
  * **Modo USB:** Lee Memorias USB y discos externos en **`exFAT`, `FAT32`, `NTFS` o `FAT`** (MBR y GPT) con **detección en caliente (Hot-Plug y Hot-Unplug)**, sin formatear a FAT32 ni límite de 4 GB.
  * **Modo Android (AOA — *Android Open Accessory*):** Transferencia directa por cable USB desde Android 9–16 **sin activar Depuración USB**, con detección automática al conectar o desconectar.
  * **Modo Red:** Transferencia por Wi-Fi o adaptador LAN USB desde PC Windows o Android, con autodescubrimiento UDP y **teclado de IP Manual en pantalla (`[X]`)** si el router bloquea broadcasts.
* **Sin necesitar espacio en la tarjeta SD:** Envía juegos directamente a Disco USB o Memoria Consola mediante Mocha FSA (con opción de SD temporal con `[L / R]`). Soporta juegos pesados (~25 GB+) y colas múltiples.
* **Soporte Bilingüe Autónomo (Español / Inglés):** Detecta automáticamente el idioma de tu Wii U, Windows o Android (en español abre en Español; en inglés u otro idioma abre en Inglés), más un botón sutil **`ES | en`** (`[L-Stick]` o táctil en Wii U).

---

## Seguridad y Protección Anti-Brick

Wii U Transfer Tools protege tu consola impidiendo reemplazar o modificar **aplicaciones y componentes del sistema de Wii U / vWii**:

* Antes de instalar en cualquiera de los 4 modos, inspecciona tanto el **ticket del sistema (`title.tik`)** como el **`title.tmd`** (compatible con firmas RSA-4096, RSA-2048 y ECDSA).
* **Bloquea ÚNICAMENTE títulos del sistema:**
  * `0x00050010` — Aplicaciones del sistema Wii U (Menú Wii U, Configuración, Editor de Mii, etc.)
  * `0x0005001B` — Datos del sistema Wii U
  * `0x00050030` — Applets del sistema Wii U
  * `0x00050001` / `0x00000001` — Firmware y módulos IOSU / OSv / vWii
* **Todo lo demás se instala libremente (NAND y USB):** Juegos físicos/eShop, updates, DLC, apps y juegos homebrew, forwarders, ports de 3DS, Virtual Console y demos entran como una app más sin restricciones. Nunca se modifica `/vol/system`, `/vol/storage_slc01` ni `/vol/storage_mlc01/sys/`.

---

## Guía Rápida de Uso

1. **En tu consola Wii U (Aroma):**
   * Copia `WiiU_Transfer.wuhb` en `SD:/wiiu/apps/WiiU_Transfer.wuhb`.
   * *(Opcional recomendado)* Copia `WiiU_Transfer_Updater.wps` en `SD:/wiiu/environments/aroma/plugins/WiiU_Transfer_Updater.wps`.
2. **Abre Wii U Transfer Tools** desde el Menú Wii U y elige uno de los 4 modos (**SD**, **USB**, **Android** o **Red**). Los juegos se detectan automáticamente al entrar.
3. **Controles:**
   * `[Cruceta]` Navegar &nbsp;|&nbsp; `[- / ZL]` Marcar cola múltiple &nbsp;|&nbsp; `[Izq / Der]` Disco USB / Memoria Consola
   * `[A]` Entrar / Instalar &nbsp;|&nbsp; `[B]` Cambiar Modo / Cancelar &nbsp;|&nbsp; `[Y]` Actualizar &nbsp;|&nbsp; `[X]` IP Manual (Modo Red)
   * `[L-Stick]` Cambiar Idioma (`ES / EN`) &nbsp;|&nbsp; `[R-Stick]` Música SI / NO &nbsp;|&nbsp; `[+]` Salir

---

## Estructura del Repositorio

* **`Wii U/`** — [WiiU_Transfer.wuhb](<Wii U/WiiU_Transfer.wuhb>), plugin Aroma [WiiU_Transfer_Updater.wps](<Wii U/WiiU_Transfer_Updater.wps>) y código fuente C++17 (`frontend/` y `aroma_updater_plugin/`).
* **`PC/`** — Interfaz Windows ([wiiu_transfer_gui.py](PC/wiiu_transfer_gui.py)), servidor NFSA TCP/UDP ([transfer_server.py](PC/transfer_server.py)) e instalador ([Instalar_WiiU_Transfer_Tools.py](PC/Instalar_WiiU_Transfer_Tools.py)).
* **`Android/`** — App nativa Android 9–16 ([WiiU_Transfer_Tools_Android.apk](Android/WiiU_Transfer_Tools_Android.apk)) y código fuente Java (`MainActivity.java`, `UsbAoaServer.java`, `NfsaTransferServer.java`).
* **`version.json`** — Manifiesto remoto consultado por el plugin Aroma, Android y PC.

---

## Agradecimientos y Créditos

Wii U Transfer Tools existe gracias al trabajo de la comunidad open-source y homebrew de Wii U. Agradecimientos especiales a:

* **[devkitPro](https://devkitpro.org/) y [WUT (Wii U Toolchain)](https://github.com/devkitPro/wut)** — `devkitPPC`, `wut`, `elf2rpl`, `wuhbtool` y portlibs de Wii U (`libcurl`, `mbedTLS`, `Brotli`, `zlib`).
* **[Aroma](https://aroma.foryour.cafe/), [MochaPayload](https://github.com/wiiu-env/MochaPayload) y [WiiUPluginSystem (WUPS)](https://github.com/wiiu-env/WiiUPluginSystem)** por **Maschell** y el equipo de **wiiu-env** — por el entorno `.wuhb`, el desbloqueo FSA para transferencia sin espacio en SD y el sistema de plugins `.wps`.
* **[WUP Installer GX2](https://github.com/wiiu-env/WUP_Installer_GX2)** *(Crediar, Yardape8000, DJPlace, Fangal-Airbag y mantenedores de Aroma)* — inspiración para el flujo clásico de instalación desde `SD:/install/`.
* **[Python](https://www.python.org/), [Pillow](https://python-pillow.org/), [PyInstaller](https://pyinstaller.org/) y el protocolo [Android Open Accessory (AOA)](https://source.android.com/docs/core/interaction/accessories/protocol)** — base de la app de Windows y la conexión USB directa sin Depuración USB en Android.

---

## Licencia

Este proyecto es software libre de código abierto bajo la **Licencia Pública General de GNU v3.0 (GPLv3)**. Consulta [LICENSE](LICENSE) para más detalles.
