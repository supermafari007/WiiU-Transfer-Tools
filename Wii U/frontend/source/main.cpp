/*
 * Wii U Transfer - Frontend Wii U (WUT + OSScreen Nativo 720p TV / GamePad)
 *
 * Modos de transferencia:
 *   1. NetFSA (Cero-SD / Mocha): Desbloquea /dev/fsa vía MochaPayload (Aroma),
 *      hace streaming TCP continuo directo a usr/tmp en USB/NAND usando doble
 *      buffer multi-core (1 MB en CPU2) e instala vía MCP limpiando al terminar.
 *   2. Direct-Sync (Cache SD): Usa el mismo streaming TCP multi-core hacia un
 *      temporal en la tarjeta SD, instala con MCP y limpia la SD automáticamente.
 */

#include <coreinit/cache.h>
#include <coreinit/filesystem_fsa.h>
#include <coreinit/ios.h>
#include <coreinit/mcp.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/messagequeue.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <nn/ac.h>
#include <nn/nets2/somemopt.h>
#include <padscore/kpad.h>
#include <sysapp/launch.h>
#include <vpad/input.h>
#include <whb/proc.h>
#include <whb/sdcard.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "../../protocol/netfsa_protocol.h"
#include "audio_player.hpp"
#include "lang.hpp"
#include "ui_canvas.hpp"
#include "usb_fat_reader.hpp"
#include "usb_aoa_reader.hpp"

namespace {

constexpr uint32_t STREAM_BUF_COUNT  = 4;               // Quad-buffer (4 x 2 MB = 8 MB de pipeline en MEM2)
constexpr uint32_t STREAM_BUF_SIZE   = 2 * 1024 * 1024; // 2 MB por buffer para máxima velocidad de escritura FSA/USB
constexpr uint32_t USB_SLICE_SIZE    = 1024 * 1024;     // 1 MB por lectura USB (evita fragmentar DMA de clusters contiguos)
constexpr uint32_t NET_SLICE_SIZE    = 512 * 1024;      // 512 KB por slice TCP con SO_RUSRBUF activo (Wi-Fi / LAN USB)
constexpr uint32_t FSA_WRITE_CHUNK   = 1024 * 1024;     // 1 MB por llamada FSAWriteFile
constexpr uint32_t STDIO_BUF_SIZE    = 512 * 1024;      // 512 KB de setvbuf para escritura rápida en SD
constexpr uint32_t SOMEMOPT_BUF_SIZE = 0x200000;        // 2 MB para pool TCP nsysnet (Wi-Fi y LAN USB a maxima velocidad)
constexpr uint32_t SOMEMOPT_STACK_SZ = 16 * 1024;
constexpr uint32_t WRITER_STACK_SIZE = 32 * 1024;
constexpr uint32_t UI_REFRESH_MS     = 450;
constexpr const char* APP_VERSION_STR = "v2.0.9";

wutaudio::AudioManager* gAudioMgr = nullptr;

class SocketMemoryBooster {
public:
    void Init() {
        if (initialized_) return;
        buf_ = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(SOMEMOPT_BUF_SIZE, 0x40));
        stack_ = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(SOMEMOPT_STACK_SZ, 0x20));
        thread_ = static_cast<OSThread*>(MEMAllocFromDefaultHeapEx(sizeof(OSThread), 0x20));
        if (!buf_ || !stack_ || !thread_) {
            CleanupAllocs();
            return;
        }
        std::memset(buf_, 0, SOMEMOPT_BUF_SIZE);
        DCFlushRange(buf_, SOMEMOPT_BUF_SIZE);

        if (!OSCreateThread(thread_, ThreadEntry, 0, this,
                            stack_ + SOMEMOPT_STACK_SZ, SOMEMOPT_STACK_SZ,
                            16, OS_THREAD_ATTRIB_AFFINITY_CPU0)) {
            CleanupAllocs();
            return;
        }
        OSThread* t = thread_;
        OSDetachThread(t);
        OSResumeThread(t);
        // Esperar confirmacion real de nsysnet antes de abrir sockets con SO_RUSRBUF
        int waitRes = somemopt(SOMEMOPT_REQUEST_WAIT_FOR_INIT, nullptr, 0, SOMEMOPT_FLAGS_NONE);
        initialized_ = true;
        ready_ = (waitRes >= 0);
    }

    static bool IsReady() { return ready_; }

private:
    static int ThreadEntry(int /*argc*/, void* argv) {
        auto* self = static_cast<SocketMemoryBooster*>(argv);
        somemopt(SOMEMOPT_REQUEST_INIT, self->buf_, SOMEMOPT_BUF_SIZE, SOMEMOPT_FLAGS_BIG_BUFFERS);
        return 0;
    }

    void CleanupAllocs() {
        if (thread_) { MEMFreeToDefaultHeap(thread_); thread_ = nullptr; }
        if (stack_)  { MEMFreeToDefaultHeap(stack_);  stack_  = nullptr; }
        if (buf_)    { MEMFreeToDefaultHeap(buf_);    buf_    = nullptr; }
    }

    uint8_t* buf_ = nullptr;
    uint8_t* stack_ = nullptr;
    OSThread* thread_ = nullptr;
    bool initialized_ = false;
    static bool ready_;
};

bool SocketMemoryBooster::ready_ = false;

constexpr uint32_t IPC_CUSTOM_GET_MOCHA_API_VERSION = 0xF8;
constexpr uint32_t MOCHA_IOCTL_UNLOCK_FSA           = 0x28;

constexpr const char* SD_TMP_BASE_FS  = "fs:/vol/external01/install/_wiiu_transfer_tmp";
constexpr const char* SD_TMP_BASE_MCP = "/vol/external01/install/_wiiu_transfer_tmp";
constexpr const char* SERVER_IP_CFG   = "fs:/vol/external01/wiiu/apps/WiiU_Transfer/server_ip.txt";

struct RemotePkg {
    std::string name;
    uint64_t totalBytes = 0;
    int fileCount = 0;
    bool marked = false;
};

struct RemoteFile {
    std::string relPath; // Relativo a la raíz del servidor (ej. "MiJuego/title.tmd")
    std::string subPath; // Relativo al paquete (ej. "title.tmd")
    uint64_t size = 0;
};

struct SdPkg {
    std::string name;
    std::string fsPath;  // fs:/vol/external01/install/MiJuego
    std::string mcpPath; // /vol/external01/install/MiJuego
    uint64_t totalBytes = 0;
    int fileCount = 0;
    bool marked = false;
};

enum class ScreenMode {
    HomeSelector = 0,
    ModeView     = 1,
    IpKeypad     = 2
};

enum class TransferMode {
    NetFsaMocha  = 0,
    DirectSyncSd = 1
};

enum class PkgSource {
    SdCard     = 0,
    UsbFat     = 1,
    AndroidMtp = 2,
    NetworkPc  = 3
};

// =========================================================================
// Proteccion anti-brick basada en tickets/TMD del sistema:
// Permite TODOS los juegos, updates, DLC, homebrew, ports de 3DS, VC, etc.
// Bloquea UNICAMENTE la modificacion o reemplazo de apps/componentes/tickets
// del sistema Wii U y vWii:
//   0x00050010 - System Applications (Menu Wii U, Ajustes, Mii Maker, etc.)
//   0x0005001B - System Data (Certificados, fuentes, datos del sistema)
//   0x00050030 - System Applets (Home Menu, Error Viewer, eShop Applet)
//   0x00050001 - Wii U OS / IOSU / Firmware
//   0x00000001 - vWii / Wii System IOS y System Menu
// =========================================================================
inline bool IsBlockedSystemTitleId(uint64_t tid) {
    uint32_t hi = static_cast<uint32_t>((tid >> 32) & 0xFFFFFFFFULL);
    return hi == 0x00050010u ||
           hi == 0x0005001Bu ||
           hi == 0x00050030u ||
           hi == 0x00050001u ||
           hi == 0x00000001u;
}

inline uint32_t Rd32BE(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t Rd64BE(const uint8_t* p) {
    return (static_cast<uint64_t>(p[0]) << 56) |
           (static_cast<uint64_t>(p[1]) << 48) |
           (static_cast<uint64_t>(p[2]) << 40) |
           (static_cast<uint64_t>(p[3]) << 32) |
           (static_cast<uint64_t>(p[4]) << 24) |
           (static_cast<uint64_t>(p[5]) << 16) |
           (static_cast<uint64_t>(p[6]) << 8)  |
           static_cast<uint64_t>(p[7]);
}

inline size_t GetSigHeaderSize(uint32_t sigType) {
    switch (sigType) {
        case 0x00010000u:
        case 0x00010003u: return 0x240; // RSA-4096
        case 0x00010001u:
        case 0x00010004u: return 0x140; // RSA-2048
        case 0x00010002u:
        case 0x00010005u: return 0x80;  // ECDSA
        default:          return 0;
    }
}

size_t ReadHeaderBytesSafe(const std::string& filePath,
                           bool useFsa,
                           FSAClientHandle fsa,
                           uint8_t* dst,
                           size_t maxLen) {
    if (useFsa && fsa >= 0) {
        // FSAReadFile requiere buffer DMA alineado a 0x40 en MEM2
        auto* dma = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(0x400, 0x40));
        if (!dma) return 0;
        std::memset(dma, 0, 0x400);
        DCInvalidateRange(dma, 0x400);
        FSAFileHandle fh = 0;
        size_t got = 0;
        if (FSAOpenFileEx(fsa, filePath.c_str(), "r", static_cast<FSMode>(0x666),
                          FS_OPEN_FLAG_NONE, 0, &fh) >= 0) {
            size_t want = std::min<size_t>(maxLen, 0x400);
            int32_t rd = FSAReadFile(fsa, dma, 1, static_cast<uint32_t>(want), fh, 0);
            FSACloseFile(fsa, fh);
            if (rd > 0) {
                DCInvalidateRange(dma, 0x400);
                got = static_cast<size_t>(rd);
                std::memcpy(dst, dma, got);
            }
        }
        MEMFreeToDefaultHeap(dma);
        return got;
    }
    FILE* fp = std::fopen(filePath.c_str(), "rb");
    if (!fp) return 0;
    size_t got = std::fread(dst, 1, maxLen, fp);
    std::fclose(fp);
    return got;
}

bool ValidateTmdFileSafety(const std::string& dirPath,
                           bool useFsa,
                           FSAClientHandle fsa,
                           uint64_t& outTid,
                           std::string& outErr) {
    outTid = 0;
    outErr.clear();
    uint8_t buf[0x340]{};

    // 1. Revisar Ticket del paquete (title.tik / TITLE.TIK): Title ID en sigHeaderSize + 0x9C
    const char* tikNames[] = {"/title.tik", "/TITLE.TIK"};
    for (const char* tn : tikNames) {
        size_t got = ReadHeaderBytesSafe(dirPath + tn, useFsa, fsa, buf, sizeof(buf));
        if (got >= 4) {
            size_t sigSz = GetSigHeaderSize(Rd32BE(buf));
            if (sigSz > 0 && got >= sigSz + 0xA4) {
                uint64_t tikTid = Rd64BE(buf + sigSz + 0x9C);
                outTid = tikTid;
                if (IsBlockedSystemTitleId(tikTid)) {
                    char ebuf[112];
                    std::snprintf(ebuf, sizeof(ebuf),
                                  wutlang::Tr("BLOQUEADO: Ticket del sistema no permitido (%08X)",
                                              "BLOCKED: System ticket not allowed (%08X)"),
                                  static_cast<unsigned>((tikTid >> 32) & 0xFFFFFFFFULL));
                    outErr = ebuf;
                    return false;
                }
                break;
            }
        }
    }

    // 2. Revisar TMD del paquete (title.tmd / TITLE.TMD): Title ID en sigHeaderSize + 0x4C
    const char* tmdNames[] = {"/title.tmd", "/TITLE.TMD"};
    for (const char* tm : tmdNames) {
        size_t got = ReadHeaderBytesSafe(dirPath + tm, useFsa, fsa, buf, sizeof(buf));
        if (got >= 4) {
            size_t sigSz = GetSigHeaderSize(Rd32BE(buf));
            if (sigSz > 0 && got >= sigSz + 0x54) {
                uint64_t tmdTid = Rd64BE(buf + sigSz + 0x4C);
                outTid = tmdTid;
                if (IsBlockedSystemTitleId(tmdTid)) {
                    char ebuf[112];
                    std::snprintf(ebuf, sizeof(ebuf),
                                  wutlang::Tr("BLOQUEADO: Componente del sistema no permitido (%08X)",
                                              "BLOCKED: System component not allowed (%08X)"),
                                  static_cast<unsigned>((tmdTid >> 32) & 0xFFFFFFFFULL));
                    outErr = ebuf;
                    return false;
                }
                break;
            }
        }
    }

    // Todo lo demas (juegos, updates, DLC, homebrew, ports, etc.) esta permitido
    return true;
}

struct AppState {
    ScreenMode screen = ScreenMode::HomeSelector;
    int homeIdx = 0; // 0=SD, 1=USB, 2=Android, 3=Red
    std::string ipEditBuf;
    int ipKeyIdx = 0;

    PkgSource source = PkgSource::SdCard;

    std::vector<SdPkg> sdPkgs;

    bool connected = false;
    std::string serverIp;
    std::string serverHost;
    uint16_t serverPort = NETFSA_TCP_PORT;

    std::vector<RemotePkg> pkgs;
    std::vector<usbfat::UsbPkg> usbPkgs;
    bool usbFatConnected = false;
    std::string usbFatDevPath;
    usbfat::UsbFatVolume usbFat;

    std::vector<usbaoa::AoaPkg> mtpPkgs;
    bool mtpConnected = false;
    std::string mtpDeviceName;
    usbaoa::UsbAoaDevice mtpDev;

    int selectedIdx = 0;
    int scrollOffset = 0;

    bool targetUsb = true;
    TransferMode mode = TransferMode::DirectSyncSd;

    bool mochaUnlocked = false;
    FSAClientHandle fsaHandle = -1;
    FSAClientHandle fsaRawHandle = -1;
    bool usbAvailable = false;
    std::string usbMountRoot;
    uint64_t usbFreeBytes = 0;
    uint64_t nandFreeBytes = 0;

    uint64_t sdFreeBytes = 0;
    bool sdMounted = false;

    bool installing = false;
    bool cancelling = false;
    int queueCurrent = 0;
    int queueTotal = 0;
    float progress = 0.0f;
    double speedMBs = 0.0;
    std::string statusLine = "Listo para transferir.";
    std::string subStatusLine;
    bool statusIsError = false;
    bool statusIsSuccess = false;

    int ActivePkgCount() const {
        if (source == PkgSource::SdCard) return static_cast<int>(sdPkgs.size());
        if (source == PkgSource::UsbFat) return static_cast<int>(usbPkgs.size());
        if (source == PkgSource::AndroidMtp) return static_cast<int>(mtpPkgs.size());
        return static_cast<int>(pkgs.size());
    }

    bool ActiveSourceConnected() const {
        if (source == PkgSource::SdCard) return sdMounted;
        if (source == PkgSource::UsbFat) return usbFatConnected;
        if (source == PkgSource::AndroidMtp) return mtpConnected;
        return connected;
    }

    const std::string& PkgName(int idx) const {
        if (source == PkgSource::SdCard) return sdPkgs[idx].name;
        if (source == PkgSource::UsbFat) return usbPkgs[idx].name;
        if (source == PkgSource::AndroidMtp) return mtpPkgs[idx].name;
        return pkgs[idx].name;
    }

    int PkgFileCount(int idx) const {
        if (source == PkgSource::SdCard) return sdPkgs[idx].fileCount;
        if (source == PkgSource::UsbFat) return static_cast<int>(usbPkgs[idx].files.size());
        if (source == PkgSource::AndroidMtp) return static_cast<int>(mtpPkgs[idx].files.size());
        return pkgs[idx].fileCount;
    }

    uint64_t PkgTotalBytes(int idx) const {
        if (source == PkgSource::SdCard) return sdPkgs[idx].totalBytes;
        if (source == PkgSource::UsbFat) return usbPkgs[idx].totalBytes;
        if (source == PkgSource::AndroidMtp) return mtpPkgs[idx].totalBytes;
        return pkgs[idx].totalBytes;
    }

    bool IsMarked(int idx) const {
        if (idx < 0 || idx >= ActivePkgCount()) return false;
        if (source == PkgSource::SdCard) return sdPkgs[idx].marked;
        if (source == PkgSource::UsbFat) return usbPkgs[idx].marked;
        if (source == PkgSource::AndroidMtp) return mtpPkgs[idx].marked;
        return pkgs[idx].marked;
    }

    void SetMarked(int idx, bool v) {
        if (idx < 0 || idx >= ActivePkgCount()) return;
        if (source == PkgSource::SdCard) sdPkgs[idx].marked = v;
        else if (source == PkgSource::UsbFat) usbPkgs[idx].marked = v;
        else if (source == PkgSource::AndroidMtp) mtpPkgs[idx].marked = v;
        else pkgs[idx].marked = v;
    }

    void ToggleMarked(int idx) {
        SetMarked(idx, !IsMarked(idx));
    }

    int MarkedCount() const {
        int c = 0;
        int n = ActivePkgCount();
        for (int i = 0; i < n; ++i) {
            if (IsMarked(i)) ++c;
        }
        return c;
    }

    uint64_t MarkedTotalBytes() const {
        uint64_t total = 0;
        int n = ActivePkgCount();
        for (int i = 0; i < n; ++i) {
            if (IsMarked(i)) {
                total += PkgTotalBytes(i);
            }
        }
        return total;
    }

    void ToggleMarkAll() {
        int n = ActivePkgCount();
        if (n <= 0) return;
        bool target = (MarkedCount() < n);
        for (int i = 0; i < n; ++i) SetMarked(i, target);
    }

    void ClampSelection() {
        int cnt = ActivePkgCount();
        if (cnt <= 0) {
            selectedIdx = 0;
            scrollOffset = 0;
            return;
        }
        selectedIdx = std::clamp(selectedIdx, 0, cnt - 1);
        int maxScroll = std::max(0, cnt - 4);
        scrollOffset = std::clamp(scrollOffset, 0, maxScroll);
        if (selectedIdx < scrollOffset) scrollOffset = selectedIdx;
        if (selectedIdx >= scrollOffset + 4) scrollOffset = selectedIdx - 3;
    }
};

enum AppAction : uint32_t {
    ACT_NONE     = 0,
    ACT_UP       = 1u << 0,
    ACT_DOWN     = 1u << 1,
    ACT_LEFT     = 1u << 2,
    ACT_RIGHT    = 1u << 3,
    ACT_A        = 1u << 4,
    ACT_B        = 1u << 5,
    ACT_Y        = 1u << 6,
    ACT_MODE_L   = 1u << 7,
    ACT_MODE_R   = 1u << 8,
    ACT_EXIT     = 1u << 9,
    ACT_X        = 1u << 10,
    ACT_MARK     = 1u << 11,
    ACT_MARK_ALL = 1u << 12,
    ACT_MUTE     = 1u << 13,
    ACT_LANG     = 1u << 14
};

struct InputSnapshot {
    uint32_t triggered = 0;
    uint32_t held = 0;
    uint32_t anyHeld = 0;
    uint32_t repeated = 0;
    bool isRepeatPulse = false;
    bool touchTap = false;
    int tapX = 0;
    int tapY = 0;
    bool cancelTouchHit = false;
};

class InputManager {
public:
    static bool IsInsideCancelRect(int x, int y) {
        return x >= 660 && x <= 1234 && y >= 386 && y <= 460;
    }

    void Init() {
        VPADSetButtonProcMode(VPAD_CHAN_0, VPAD_BUTTON_PROC_MODE_TIGHT);
        KPADInit();
        WPADEnableURCC(TRUE);
        for (int c = 0; c < 4; ++c) {
            KPADSetButtonProcMode(static_cast<KPADChan>(c), KPAD_BUTTON_PROC_MODE_TIGHT);
        }
    }

    void Shutdown() {
        KPADShutdown();
    }

    void Flush() {
        (void)SampleAll(false);
        repeatAction_ = ACT_NONE;
    }

    void BeginInstallGuard() {
        Flush();
        waitTouchReleaseForCancel_ = (touchHeld_ || touchLatch_);
    }

    void EndInstallGuard() {
        Flush();
        waitReleaseForMenu_ = true;
    }

    InputSnapshot Poll(bool hasForeground) {
        if (!hasForeground) {
            Flush();
            return InputSnapshot{};
        }

        InputSnapshot snap = SampleAll(true);
        OSTime now = OSGetSystemTime();

        // Auto-repeticion para Navegacion Vertical (420 ms inicial, 110 ms pulso)
        snap.repeated = snap.triggered;
        snap.isRepeatPulse = false;
        uint32_t heldDir = ACT_NONE;
        if ((snap.held & ACT_UP) && !(snap.held & ACT_DOWN)) heldDir = ACT_UP;
        else if ((snap.held & ACT_DOWN) && !(snap.held & ACT_UP)) heldDir = ACT_DOWN;

        if (snap.triggered & (ACT_UP | ACT_DOWN)) {
            repeatAction_ = heldDir;
            repeatNextTicks_ = now + OSMillisecondsToTicks(420);
        } else if (heldDir != ACT_NONE && heldDir == repeatAction_) {
            if (now >= repeatNextTicks_) {
                snap.repeated |= heldDir;
                snap.isRepeatPulse = true;
                repeatNextTicks_ = now + OSMillisecondsToTicks(110);
            }
        } else if (heldDir != ACT_NONE) {
            repeatAction_ = heldDir;
            repeatNextTicks_ = now + OSMillisecondsToTicks(420);
        } else {
            repeatAction_ = ACT_NONE;
        }

        if (waitReleaseForMenu_) {
            snap.triggered &= ~(ACT_A | ACT_B);
            snap.repeated &= ~(ACT_A | ACT_B);
            snap.touchTap = false;
            if ((snap.held & (ACT_A | ACT_B)) == 0 && !touchHeld_ && !touchLatch_) {
                waitReleaseForMenu_ = false;
            }
        }
        return snap;
    }

private:
    static uint32_t MapVpad(uint32_t bits) {
        uint32_t act = ACT_NONE;
        if (bits & (VPAD_BUTTON_UP | VPAD_STICK_L_EMULATION_UP))       act |= ACT_UP;
        if (bits & (VPAD_BUTTON_DOWN | VPAD_STICK_L_EMULATION_DOWN))   act |= ACT_DOWN;
        if (bits & (VPAD_BUTTON_LEFT | VPAD_STICK_L_EMULATION_LEFT))   act |= ACT_LEFT;
        if (bits & (VPAD_BUTTON_RIGHT | VPAD_STICK_L_EMULATION_RIGHT)) act |= ACT_RIGHT;
        if (bits & VPAD_BUTTON_A)                                      act |= ACT_A;
        if (bits & VPAD_BUTTON_B)                                      act |= ACT_B;
        if (bits & VPAD_BUTTON_X)                                      act |= ACT_X;
        if (bits & VPAD_BUTTON_Y)                                      act |= ACT_Y;
        if (bits & VPAD_BUTTON_L)                                      act |= ACT_MODE_L;
        if (bits & VPAD_BUTTON_R)                                      act |= ACT_MODE_R;
        if (bits & (VPAD_BUTTON_MINUS | VPAD_BUTTON_ZL))               act |= ACT_MARK;
        if (bits & VPAD_BUTTON_ZR)                                     act |= ACT_MARK_ALL;
        if (bits & VPAD_BUTTON_STICK_R)                                act |= ACT_MUTE;
        if (bits & VPAD_BUTTON_STICK_L)                                act |= ACT_LANG;
        if (bits & VPAD_BUTTON_PLUS)                                   act |= ACT_EXIT;
        return act;
    }

    static uint32_t MapKpadPro(uint32_t bits) {
        uint32_t act = ACT_NONE;
        if (bits & (WPAD_PRO_BUTTON_UP | WPAD_PRO_STICK_L_EMULATION_UP))       act |= ACT_UP;
        if (bits & (WPAD_PRO_BUTTON_DOWN | WPAD_PRO_STICK_L_EMULATION_DOWN))   act |= ACT_DOWN;
        if (bits & (WPAD_PRO_BUTTON_LEFT | WPAD_PRO_STICK_L_EMULATION_LEFT))   act |= ACT_LEFT;
        if (bits & (WPAD_PRO_BUTTON_RIGHT | WPAD_PRO_STICK_L_EMULATION_RIGHT)) act |= ACT_RIGHT;
        if (bits & WPAD_PRO_BUTTON_A)                                          act |= ACT_A;
        if (bits & WPAD_PRO_BUTTON_B)                                          act |= ACT_B;
        if (bits & WPAD_PRO_BUTTON_X)                                          act |= ACT_X;
        if (bits & WPAD_PRO_BUTTON_Y)                                          act |= ACT_Y;
        if (bits & WPAD_PRO_BUTTON_L)                                          act |= ACT_MODE_L;
        if (bits & WPAD_PRO_BUTTON_R)                                          act |= ACT_MODE_R;
        if (bits & (WPAD_PRO_BUTTON_MINUS | WPAD_PRO_BUTTON_ZL))               act |= ACT_MARK;
        if (bits & WPAD_PRO_BUTTON_ZR)                                         act |= ACT_MARK_ALL;
        if (bits & WPAD_PRO_BUTTON_STICK_R)                                    act |= ACT_MUTE;
        if (bits & WPAD_PRO_BUTTON_STICK_L)                                    act |= ACT_LANG;
        if (bits & WPAD_PRO_BUTTON_PLUS)                                       act |= ACT_EXIT;
        return act;
    }

    static uint32_t MapKpadClassic(uint32_t bits) {
        uint32_t act = ACT_NONE;
        if (bits & (WPAD_CLASSIC_BUTTON_UP | WPAD_CLASSIC_STICK_L_EMULATION_UP))       act |= ACT_UP;
        if (bits & (WPAD_CLASSIC_BUTTON_DOWN | WPAD_CLASSIC_STICK_L_EMULATION_DOWN))   act |= ACT_DOWN;
        if (bits & (WPAD_CLASSIC_BUTTON_LEFT | WPAD_CLASSIC_STICK_L_EMULATION_LEFT))   act |= ACT_LEFT;
        if (bits & (WPAD_CLASSIC_BUTTON_RIGHT | WPAD_CLASSIC_STICK_L_EMULATION_RIGHT)) act |= ACT_RIGHT;
        if (bits & WPAD_CLASSIC_BUTTON_A)                                              act |= ACT_A;
        if (bits & WPAD_CLASSIC_BUTTON_B)                                              act |= ACT_B;
        if (bits & WPAD_CLASSIC_BUTTON_X)                                              act |= ACT_X;
        if (bits & WPAD_CLASSIC_BUTTON_Y)                                              act |= ACT_Y;
        if (bits & WPAD_CLASSIC_BUTTON_L)                                              act |= ACT_MODE_L;
        if (bits & WPAD_CLASSIC_BUTTON_R)                                              act |= ACT_MODE_R;
        if (bits & (WPAD_CLASSIC_BUTTON_MINUS | WPAD_CLASSIC_BUTTON_ZL))               act |= ACT_MARK;
        if (bits & WPAD_CLASSIC_BUTTON_ZR)                                             act |= ACT_MARK_ALL;
        if (bits & WPAD_CLASSIC_BUTTON_PLUS)                                           act |= ACT_EXIT;
        return act;
    }

    static uint32_t MapKpadCore(uint32_t bits) {
        uint32_t act = ACT_NONE;
        if (bits & WPAD_BUTTON_UP)    act |= ACT_UP;
        if (bits & WPAD_BUTTON_DOWN)  act |= ACT_DOWN;
        if (bits & WPAD_BUTTON_LEFT)  act |= ACT_LEFT;
        if (bits & WPAD_BUTTON_RIGHT) act |= ACT_RIGHT;
        if (bits & WPAD_BUTTON_A)     act |= ACT_A;
        if (bits & WPAD_BUTTON_B)     act |= ACT_B;
        if (bits & WPAD_BUTTON_1)     act |= ACT_Y;
        if (bits & WPAD_BUTTON_MINUS) act |= ACT_MARK;
        if (bits & WPAD_BUTTON_2)     act |= ACT_MODE_R;
        if (bits & WPAD_BUTTON_PLUS)  act |= ACT_EXIT;
        return act;
    }

    static bool TryGetCalibratedTouch(const VPADStatus& s, int& outX, int& outY) {
        if (s.tpFiltered1.touched && s.tpFiltered1.validity == VPAD_VALID) {
            VPADTouchData tp{};
            VPADGetTPCalibratedPointEx(VPAD_CHAN_0, VPAD_TP_1280X720, &tp, &s.tpFiltered1);
            if (tp.touched && tp.validity == VPAD_VALID) {
                outX = static_cast<int>(tp.x);
                outY = static_cast<int>(tp.y);
                return true;
            }
        }
        if (s.tpNormal.touched && s.tpNormal.validity == VPAD_VALID) {
            VPADTouchData tp{};
            VPADGetTPCalibratedPointEx(VPAD_CHAN_0, VPAD_TP_1280X720, &tp, &s.tpNormal);
            if (tp.touched && tp.validity == VPAD_VALID) {
                outX = static_cast<int>(tp.x);
                outY = static_cast<int>(tp.y);
                return true;
            }
        }
        return false;
    }

    InputSnapshot SampleAll(bool emitEvents) {
        InputSnapshot snap{};
        OSTime now = OSGetSystemTime();

        // 1. GamePad (VPAD): vaciar hasta 16 muestras en orden cronologico
        VPADReadError vErr = VPAD_READ_SUCCESS;
        int32_t vn = VPADRead(VPAD_CHAN_0, vpadBuf_, 16, &vErr);
        if (vn > 0 && vErr == VPAD_READ_SUCCESS) {
            int32_t count = std::min<int32_t>(vn, 16);
            uint32_t vTrig = 0;
            uint32_t vAnyHeld = 0;
            for (int32_t i = count - 1; i >= 0; --i) {
                const VPADStatus& s = vpadBuf_[i];
                vTrig |= MapVpad(s.trigger);
                vAnyHeld |= MapVpad(s.hold);

                int tx = 0;
                int ty = 0;
                if (TryGetCalibratedTouch(s, tx, ty)) {
                    if (emitEvents && !waitTouchReleaseForCancel_ && IsInsideCancelRect(tx, ty)) {
                        snap.cancelTouchHit = true;
                    }
                    if (!touchLatch_) {
                        touchLatch_ = true;
                        if (emitEvents && !snap.touchTap) {
                            snap.touchTap = true;
                            snap.tapX = tx;
                            snap.tapY = ty;
                        }
                    }
                }
            }
            vpadHeld_ = MapVpad(vpadBuf_[0].hold);
            snap.triggered |= vTrig;
            snap.anyHeld |= vAnyHeld;

            bool newestRawTouched = (vpadBuf_[0].tpFiltered1.touched != 0) ||
                                    (vpadBuf_[0].tpNormal.touched != 0);
            touchHeld_ = newestRawTouched;
            if (newestRawTouched) {
                wasRawTouched_ = true;
            } else {
                if (wasRawTouched_) {
                    wasRawTouched_ = false;
                    untouchedSince_ = now;
                } else if (OSTicksToMilliseconds(now - untouchedSince_) >= 45) {
                    touchLatch_ = false;
                    waitTouchReleaseForCancel_ = false;
                }
            }
        } else if (vErr == VPAD_READ_NO_SAMPLES || vErr == VPAD_READ_BUSY) {
            if (!touchHeld_ && !wasRawTouched_ &&
                OSTicksToMilliseconds(now - untouchedSince_) >= 45) {
                touchLatch_ = false;
                waitTouchReleaseForCancel_ = false;
            }
        } else {
            vpadHeld_ = 0;
            touchHeld_ = false;
            wasRawTouched_ = false;
            touchLatch_ = false;
            waitTouchReleaseForCancel_ = false;
        }

        // 2. Controles adicionales (Pro Controller, Classic, Wii Remote) via KPAD
        for (int c = 0; c < 4; ++c) {
            KPADError kErr = KPAD_ERROR_OK;
            uint32_t kn = KPADReadEx(static_cast<KPADChan>(c), kpadBuf_, 16, &kErr);
            if (kn > 0 && kErr == KPAD_ERROR_OK) {
                int32_t count = static_cast<int32_t>(std::min<uint32_t>(kn, 16));
                uint32_t kTrig = 0;
                uint32_t kAnyHeld = 0;
                uint32_t latestHeld = 0;
                for (int32_t i = count - 1; i >= 0; --i) {
                    const KPADStatus& ks = kpadBuf_[i];
                    if (ks.extensionType == WPAD_EXT_DEV_NOT_FOUND) continue;

                    uint32_t stTrig = 0;
                    uint32_t stHeld = 0;
                    if (ks.extensionType == WPAD_EXT_PRO_CONTROLLER) {
                        stTrig = MapKpadPro(ks.pro.trigger);
                        stHeld = MapKpadPro(ks.pro.hold);
                    } else {
                        stTrig = MapKpadCore(ks.trigger);
                        stHeld = MapKpadCore(ks.hold);
                        if (ks.extensionType == WPAD_EXT_CLASSIC ||
                            ks.extensionType == WPAD_EXT_MPLUS_CLASSIC) {
                            stTrig |= MapKpadClassic(ks.classic.trigger);
                            stHeld |= MapKpadClassic(ks.classic.hold);
                        }
                    }
                    kTrig |= stTrig;
                    kAnyHeld |= stHeld;
                    if (i == 0) latestHeld = stHeld;
                }
                kpadHeld_[c] = latestHeld;
                snap.triggered |= kTrig;
                snap.anyHeld |= kAnyHeld;
            } else if (kErr != KPAD_ERROR_NO_SAMPLES && kErr != KPAD_ERROR_BUSY) {
                kpadHeld_[c] = 0;
            }
        }

        snap.held = vpadHeld_;
        for (int c = 0; c < 4; ++c) {
            snap.held |= kpadHeld_[c];
        }
        snap.anyHeld |= snap.held;
        if (!emitEvents) {
            snap.triggered = 0;
            snap.touchTap = false;
            snap.cancelTouchHit = false;
        }
        return snap;
    }

    VPADStatus vpadBuf_[16]{};
    KPADStatus kpadBuf_[16]{};

    uint32_t vpadHeld_ = 0;
    uint32_t kpadHeld_[4]{};

    bool touchHeld_ = false;
    bool wasRawTouched_ = false;
    bool touchLatch_ = false;
    OSTime untouchedSince_ = 0;

    bool waitTouchReleaseForCancel_ = false;
    bool waitReleaseForMenu_ = false;

    uint32_t repeatAction_ = ACT_NONE;
    OSTime repeatNextTicks_ = 0;
};

enum WriterMsgCmd : uint32_t {
    WCMD_WRITE = 0,
    WCMD_SYNC  = 1,
    WCMD_QUIT  = 2
};

struct WriterContext {
    bool useFsa = true;
    FSAClientHandle fsaHandle = -1;
    FSAFileHandle fsaFile = 0;
    FILE* stdioFile = nullptr;

    uint8_t* bufs[STREAM_BUF_COUNT]{nullptr, nullptr, nullptr, nullptr};
    OSMessageQueue freeQ{};
    OSMessageQueue writeQ{};
    OSMessageQueue ackQ{};
    OSMessage freeMsgs[STREAM_BUF_COUNT]{};
    OSMessage writeMsgs[16]{};
    OSMessage ackMsgs[4]{};

    volatile bool writeError = false;
    volatile bool cancelRequested = false;
    volatile FSError lastFsaErr = static_cast<FSError>(0);
};

int WriterThreadEntry(int /*argc*/, void* argv) {
    auto* ctx = static_cast<WriterContext*>(argv);
    OSMessage msg{};
    while (OSReceiveMessage(&ctx->writeQ, &msg, OS_MESSAGE_FLAGS_BLOCKING)) {
        uint32_t cmd = msg.args[1];
        if (cmd == WCMD_QUIT) {
            break;
        }
        if (cmd == WCMD_SYNC) {
            OSMessage ack{};
            OSSendMessage(&ctx->ackQ, &ack, OS_MESSAGE_FLAGS_BLOCKING);
            continue;
        }

        uintptr_t idx = reinterpret_cast<uintptr_t>(msg.message);
        uint32_t bytes = msg.args[0];

        if (!ctx->writeError && !ctx->cancelRequested && bytes > 0) {
            if (ctx->useFsa) {
                DCFlushRange(ctx->bufs[idx], bytes);
                uint32_t written = 0;
                while (written < bytes && !ctx->cancelRequested) {
                    uint32_t chunk = std::min<uint32_t>(FSA_WRITE_CHUNK, bytes - written);
                    FSError wRes = FSAWriteFile(ctx->fsaHandle,
                                                ctx->bufs[idx] + written,
                                                1, chunk,
                                                ctx->fsaFile, FSA_WRITE_FLAG_NONE);
                    if (wRes < 0 || static_cast<uint32_t>(wRes) != chunk) {
                        ctx->lastFsaErr = wRes;
                        ctx->writeError = true;
                        break;
                    }
                    written += chunk;
                }
            } else {
                if (std::fwrite(ctx->bufs[idx], 1, bytes, ctx->stdioFile) != bytes) {
                    ctx->writeError = true;
                }
            }
        }

        OSMessage retMsg{};
        retMsg.message = reinterpret_cast<void*>(idx);
        OSSendMessage(&ctx->freeQ, &retMsg, OS_MESSAGE_FLAGS_BLOCKING);
    }
    return 0;
}

struct NetCancelCtx {
    wutui::UiCanvas* ui = nullptr;
    AppState* st = nullptr;
    InputManager* input = nullptr;
    OSTime* lastDrawTicks = nullptr;
    bool cancelled = false;
};

bool PollCancelAndRender(wutui::UiCanvas& ui,
                         AppState& st,
                         InputManager& input,
                         OSTime& lastDrawTicks);

bool CheckNetAlive(NetCancelCtx* ctx) {
    if (!ctx) return WHBProcIsRunning() != FALSE;
    if (ctx->cancelled) return false;
    if (!PollCancelAndRender(*ctx->ui, *ctx->st, *ctx->input, *ctx->lastDrawTicks)) {
        ctx->cancelled = true;
        return false;
    }
    return true;
}

bool SendExact(int sock, const void* data, size_t len, int timeoutMs = 8000, NetCancelCtx* ctx = nullptr) {
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    OSTime lastActivity = OSGetSystemTime();
    OSTime lastCheck = lastActivity;

    while (sent < len) {
        OSTime now = OSGetSystemTime();
        if (OSTicksToMilliseconds(now - lastCheck) >= 35) {
            lastCheck = now;
            if (!CheckNetAlive(ctx)) return false;
        }

        ssize_t n = send(sock, ptr + sent, len - sent, MSG_DONTWAIT);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            lastActivity = OSGetSystemTime();
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == 6)) {
            if (!CheckNetAlive(ctx)) return false;
            lastCheck = OSGetSystemTime();
            if (OSTicksToMilliseconds(lastCheck - lastActivity) >= static_cast<uint64_t>(std::max(0, timeoutMs))) {
                return false;
            }

            struct pollfd pfd{sock, POLLOUT, 0};
            int pr = poll(&pfd, 1, 15);
            if (pr < 0 && errno != EINTR && errno != EAGAIN) return false;
            continue;
        }
        return false;
    }
    return true;
}

bool RecvExact(int sock, void* data, size_t len, int timeoutMs = 15000, NetCancelCtx* ctx = nullptr) {
    uint8_t* ptr = static_cast<uint8_t*>(data);
    size_t got = 0;
    OSTime lastActivity = OSGetSystemTime();
    OSTime lastCheck = lastActivity;

    while (got < len) {
        size_t want = std::min<size_t>(len - got, 128 * 1024);
        ssize_t n = recv(sock, ptr + got, want, MSG_DONTWAIT);
        if (n > 0) {
            got += static_cast<size_t>(n);
            lastActivity = OSGetSystemTime();
            if (OSTicksToMilliseconds(lastActivity - lastCheck) >= 180) {
                lastCheck = lastActivity;
                if (!CheckNetAlive(ctx)) return false;
            }
            continue;
        }
        if (n == 0) return false;
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == 6) {
            OSTime now = OSGetSystemTime();
            if (OSTicksToMilliseconds(now - lastCheck) >= 180) {
                lastCheck = now;
                if (!CheckNetAlive(ctx)) return false;
            }
            if (OSTicksToMilliseconds(now - lastActivity) >= static_cast<uint64_t>(std::max(0, timeoutMs))) {
                return false;
            }
            struct pollfd pfd{sock, POLLIN, 0};
            int pr = poll(&pfd, 1, 100);
            if (pr < 0 && errno != EINTR && errno != EAGAIN) return false;
            continue;
        }
        return false;
    }
    return true;
}

int ConnectTcp(const std::string& ip, uint16_t port, int timeoutMs = 4000, NetCancelCtx* ctx = nullptr) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes));
    setsockopt(sock, SOL_SOCKET, SO_WINSCALE, &yes, sizeof(yes));
    setsockopt(sock, SOL_SOCKET, SO_TCPSACK, &yes, sizeof(yes));
    setsockopt(sock, SOL_SOCKET, SO_NOSLOWSTART, &yes, sizeof(yes));
    if (SocketMemoryBooster::IsReady()) {
        setsockopt(sock, SOL_SOCKET, SO_RUSRBUF, &yes, sizeof(yes));
    }
    int rcvBuf = 256 * 1024;
    if (setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf)) < 0) {
        rcvBuf = 128 * 1024;
        if (setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf)) < 0) {
            rcvBuf = 65536;
            setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
        }
    }
    int sndBuf = 65536;
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));
    setsockopt(sock, SOL_TCP, TCP_NODELAY, &yes, sizeof(yes));
    setsockopt(sock, SOL_TCP, TCP_NOACKDELAY, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) <= 0) {
        close(sock);
        return -1;
    }

    int nb = 1;
    setsockopt(sock, SOL_SOCKET, SO_NONBLOCK, &nb, sizeof(nb));

    int cr = connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (cr < 0) {
        if (errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EAGAIN) {
            close(sock);
            return -1;
        }

        bool connected = false;
        OSTime start = OSGetSystemTime();
        uint64_t limitMs = static_cast<uint64_t>(std::max(0, timeoutMs));
        while (OSTicksToMilliseconds(OSGetSystemTime() - start) < limitMs) {
            if (!CheckNetAlive(ctx)) {
                close(sock);
                return -1;
            }
            struct pollfd pfd{sock, POLLOUT, 0};
            int pr = poll(&pfd, 1, 40);
            if (pr > 0) {
                int soErr = 0;
                socklen_t errLen = sizeof(soErr);
                if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &errLen) == 0 && soErr == 0 &&
                    (pfd.revents & POLLOUT) != 0 &&
                    (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0) {
                    connected = true;
                }
                break;
            }
            if (pr < 0 && errno != EINTR) {
                break;
            }
        }
        if (!connected) {
            close(sock);
            return -1;
        }
    }

    nb = 0;
    setsockopt(sock, SOL_SOCKET, SO_NONBLOCK, &nb, sizeof(nb));
    return sock;
}

bool SendCmdAndHeader(int sock,
                      uint8_t cmd,
                      const void* payload,
                      uint32_t len,
                      NetFsaHeader& outResp,
                      NetCancelCtx* ctx = nullptr) {
    NetFsaHeader hdr{};
    hdr.magic[0] = NETFSA_MAGIC_0;
    hdr.magic[1] = NETFSA_MAGIC_1;
    hdr.magic[2] = NETFSA_MAGIC_2;
    hdr.magic[3] = NETFSA_MAGIC_3;
    hdr.version  = NETFSA_VERSION;
    hdr.cmdOrStatus = cmd;
    hdr.flags    = 0;
    hdr.payloadLen = len;

    if (!SendExact(sock, &hdr, sizeof(hdr), 5000, ctx)) return false;
    if (len > 0 && !SendExact(sock, payload, len, 5000, ctx)) return false;
    if (!RecvExact(sock, &outResp, sizeof(outResp), 10000, ctx)) return false;

    return outResp.magic[0] == NETFSA_MAGIC_0 &&
           outResp.magic[1] == NETFSA_MAGIC_1 &&
           outResp.magic[2] == NETFSA_MAGIC_2 &&
           outResp.magic[3] == NETFSA_MAGIC_3;
}

void EnsureDirRecursive(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' || i + 1 == path.size()) {
            if (cur == "fs:" || cur == "fs:/" || cur == "fs:/vol" || cur == "fs:/vol/external01") {
                continue;
            }
            mkdir(cur.c_str(), 0777);
        }
    }
}

void RemoveDirRecursive(const std::string& path) {
    DIR* dir = opendir(path.c_str());
    if (!dir) return;
    struct dirent* ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        std::string child = path + "/" + ent->d_name;
        struct stat st{};
        if (stat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            RemoveDirRecursive(child);
        } else {
            remove(child.c_str());
        }
    }
    closedir(dir);
    rmdir(path.c_str());
}

void UpdateAllFreeSpace(AppState& st) {
    struct statvfs vfs{};
    if (statvfs("fs:/vol/external01/", &vfs) == 0) {
        st.sdMounted = true;
        st.sdFreeBytes = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
    }

    st.usbAvailable = false;
    st.usbMountRoot.clear();
    st.usbFreeBytes = 0;
    st.nandFreeBytes = 0;

    if (!st.mochaUnlocked || st.fsaHandle < 0) return;

    // En Aroma, FSAGetFreeSpaceSize sobre /vol/external01 evita falsos 0 B cuando statvfs falla
    uint64_t sdFree = 0;
    if (FSAGetFreeSpaceSize(st.fsaHandle, "/vol/external01", &sdFree) >= 0) {
        st.sdMounted = true;
        st.sdFreeBytes = sdFree;
    }

    const char* usbCandidates[] = {
        "/vol/storage_usb01", "/vol/storage_usb02",
        "/vol/storage_usb03", "/vol/storage_usb04"
    };
    for (const char* cand : usbCandidates) {
        uint64_t freeB = 0;
        if (FSAGetFreeSpaceSize(st.fsaHandle, cand, &freeB) >= 0) {
            st.usbAvailable = true;
            st.usbMountRoot = cand;
            st.usbFreeBytes = freeB;
            break;
        }
    }

    uint64_t nandFree = 0;
    if (FSAGetFreeSpaceSize(st.fsaHandle, "/vol/storage_mlc01", &nandFree) >= 0) {
        st.nandFreeBytes = nandFree;
    }
}

void InitMochaFsa(AppState& st) {
    st.mochaUnlocked = false;
    st.fsaHandle = -1;
    st.fsaRawHandle = -1;

    IOSHandle mcpFd = static_cast<IOSHandle>(IOS_Open("/dev/mcp", IOS_OPEN_READ));
    if (mcpFd < 0) return;

    alignas(0x40) uint32_t ioBuf[0x40 / 4]{};
    ioBuf[0] = IPC_CUSTOM_GET_MOCHA_API_VERSION;
    IOSError iErr = IOS_Ioctl(mcpFd, 100, ioBuf, 4, ioBuf, 8);
    IOS_Close(mcpFd);

    if (iErr != IOS_ERROR_OK || ioBuf[0] != 0xCAFEBABE || ioBuf[1] < 1) {
        return;
    }

    FSAInit();
    FSAClientHandle h = FSAAddClient(nullptr);
    if (h < 0) return;

    alignas(0x40) int dummy[0x40 / 4]{};
    if (IOS_Ioctl(static_cast<IOSHandle>(h), MOCHA_IOCTL_UNLOCK_FSA, dummy, sizeof(dummy), dummy, sizeof(dummy)) != IOS_ERROR_OK) {
        FSADelClient(h);
        return;
    }

    st.fsaHandle = h;
    st.mochaUnlocked = true;
    st.mode = TransferMode::NetFsaMocha;

    // Segundo cliente FSA independiente para lecturas crudas del pendrive FAT32 en paralelo con CPU2
    FSAClientHandle rh = FSAAddClient(nullptr);
    if (rh >= 0) {
        alignas(0x40) int dummyRaw[0x40 / 4]{};
        if (IOS_Ioctl(static_cast<IOSHandle>(rh), MOCHA_IOCTL_UNLOCK_FSA,
                      dummyRaw, sizeof(dummyRaw), dummyRaw, sizeof(dummyRaw)) == IOS_ERROR_OK) {
            st.fsaRawHandle = rh;
        } else {
            FSADelClient(rh);
        }
    }
}

void ShutdownMochaFsa(AppState& st) {
    st.mtpDev.Shutdown();
    st.mtpConnected = false;
    st.usbFat.Shutdown();
    st.usbFatConnected = false;
    if (st.fsaRawHandle >= 0) {
        FSADelClient(st.fsaRawHandle);
        st.fsaRawHandle = -1;
    }
    if (st.fsaHandle >= 0) {
        FSADelClient(st.fsaHandle);
        st.fsaHandle = -1;
    }
    st.mochaUnlocked = false;
}

bool ScanSdPackages(AppState& st) {
    st.sdPkgs.clear();
    UpdateAllFreeSpace(st);
    if (!st.sdMounted) {
        st.statusIsError = true;
        st.statusIsSuccess = false;
        st.statusLine = wutlang::Tr("Tarjeta SD no detectada.", "SD Card not detected.");
        st.subStatusLine = wutlang::Tr("Inserta la tarjeta SD con carpetas WUP en /install/.",
                                       "Insert the SD card with WUP folders in /install/.");
        return false;
    }

    struct SdRootPair {
        const char* fsDir;
        const char* mcpDir;
    };
    const SdRootPair roots[] = {
        {"fs:/vol/external01/install", "/vol/external01/install"},
        {"fs:/vol/external01/wiiu/install", "/vol/external01/wiiu/install"}
    };

    int blockedSysCount = 0;
    for (const auto& r : roots) {
        DIR* dir = opendir(r.fsDir);
        if (!dir) continue;
        struct dirent* ent = nullptr;
        while ((ent = readdir(dir)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            if (std::strcmp(ent->d_name, "_wiiu_transfer_tmp") == 0) continue;
            std::string fullFs = std::string(r.fsDir) + "/" + ent->d_name;
            struct stat sbuf{};
            if (stat(fullFs.c_str(), &sbuf) != 0 || !S_ISDIR(sbuf.st_mode)) continue;

            // Verificar que contenga title.tmd o title.tik y que no sea titulo/ticket del sistema
            struct stat ts1{}, ts2{};
            bool hasWup = (stat((fullFs + "/title.tmd").c_str(), &ts1) == 0 ||
                           stat((fullFs + "/TITLE.TMD").c_str(), &ts2) == 0);
            if (!hasWup) continue;

            uint64_t tid = 0;
            std::string secErr;
            if (!ValidateTmdFileSafety(fullFs, false, -1, tid, secErr)) {
                ++blockedSysCount;
                continue;
            }

            uint64_t totalB = 0;
            int fCnt = 0;
            DIR* sub = opendir(fullFs.c_str());
            if (sub) {
                struct dirent* se = nullptr;
                while ((se = readdir(sub)) != nullptr) {
                    if (se->d_name[0] == '.') continue;
                    std::string fp = fullFs + "/" + se->d_name;
                    struct stat fsb{};
                    if (stat(fp.c_str(), &fsb) == 0 && S_ISREG(fsb.st_mode)) {
                        totalB += static_cast<uint64_t>(fsb.st_size);
                        ++fCnt;
                    }
                }
                closedir(sub);
            }
            if (fCnt == 0) continue;

            SdPkg p;
            p.name = ent->d_name;
            p.fsPath = fullFs;
            p.mcpPath = std::string(r.mcpDir) + "/" + ent->d_name;
            p.totalBytes = totalB;
            p.fileCount = fCnt;
            st.sdPkgs.push_back(std::move(p));
        }
        closedir(dir);
    }

    std::sort(st.sdPkgs.begin(), st.sdPkgs.end(), [](const SdPkg& a, const SdPkg& b) {
        return a.name < b.name;
    });
    st.selectedIdx = 0;
    st.scrollOffset = 0;
    st.statusIsError = false;
    st.statusIsSuccess = !st.sdPkgs.empty();

    if (st.sdPkgs.empty()) {
        st.statusLine = wutlang::Tr("No hay juegos en SD:/install/", "No games found in SD:/install/");
        st.subStatusLine = blockedSysCount > 0
            ? wutlang::Tr("Se ocultaron titulos del sistema por seguridad.",
                          "System titles were hidden for safety.")
            : wutlang::Tr("Copia tus carpetas WUP en SD:/install/ y pulsa [Y].",
                          "Copy your WUP folders into SD:/install/ and press [Y].");
    } else {
        st.statusLine = wutlang::Tr("Tarjeta SD lista (SD:/install/)", "SD Card ready (SD:/install/)");
        st.subStatusLine = std::to_string(st.sdPkgs.size()) +
                           wutlang::Tr(" juego(s) listo(s) para instalar.", " game(s) ready to install.");
    }
    return true;
}

bool ScanAndroidMtp(AppState& st) {
    st.mtpDev.Disconnect();
    st.mtpPkgs.clear();
    st.mtpConnected = false;
    st.mtpDeviceName.clear();

    std::string devName;
    std::string diag;
    if (!st.mtpDev.ProbeAndConnect(devName, diag)) {
        st.statusIsError = true;
        st.statusIsSuccess = false;
        st.statusLine = diag;
        st.subStatusLine = wutlang::Tr("Conecta tu Memoria USB o Android al puerto USB frontal.",
                                       "Connect your USB Drive or Android to the front USB port.");
        return false;
    }

    st.mtpConnected = true;
    st.mtpDeviceName = devName;
    std::string scanDiag;
    st.mtpDev.ScanWupPackages(st.mtpPkgs, scanDiag);
    st.selectedIdx = 0;
    st.scrollOffset = 0;

    st.statusIsError = false;
    st.statusIsSuccess = true;
    st.statusLine = std::string(wutlang::Tr("Android conectado (", "Android connected (")) + devName + ")";
    st.subStatusLine = st.mtpPkgs.empty()
        ? wutlang::Tr("No se encontraron juegos en /WiiU_Transfer o /Download.",
                      "No games found in /WiiU_Transfer or /Download.")
        : (std::to_string(st.mtpPkgs.size()) +
           wutlang::Tr(" juego(s) listo(s) para instalar.", " game(s) ready to install."));
    return true;
}

bool ScanUsbPendrive(AppState& st) {
    st.usbFat.Unmount();
    st.usbPkgs.clear();
    st.usbFatConnected = false;
    st.usbFatDevPath.clear();

    if (!st.mochaUnlocked || st.fsaRawHandle < 0) {
        st.statusIsError = true;
        st.statusIsSuccess = false;
        st.statusLine = wutlang::Tr("No se pudo acceder al puerto USB.", "Could not access USB port.");
        st.subStatusLine.clear();
        return false;
    }

    std::string devPath;
    std::string diag;
    if (!st.usbFat.ProbeAndMount(st.fsaRawHandle, devPath, diag)) {
        st.statusIsError = true;
        st.statusIsSuccess = false;
        st.statusLine = diag;
        st.subStatusLine = wutlang::Tr("Conecta tu Memoria USB o Android al puerto USB frontal.",
                                       "Connect your USB Drive or Android to the front USB port.");
        return false;
    }

    st.usbFatConnected = true;
    st.usbFatDevPath = devPath;
    st.usbFat.ScanWupPackages(st.usbPkgs);
    st.selectedIdx = 0;
    st.scrollOffset = 0;

    st.statusIsError = false;
    st.statusIsSuccess = true;
    st.statusLine = std::string(wutlang::Tr("Memoria USB detectada (", "USB Drive detected (")) + st.usbFat.FsName() + ")";
    st.subStatusLine = st.usbPkgs.empty()
        ? wutlang::Tr("No se encontraron carpetas de juegos en la Memoria USB.",
                      "No game folders found on USB Drive.")
        : (std::to_string(st.usbPkgs.size()) +
           wutlang::Tr(" juego(s) listo(s) para instalar.", " game(s) ready to install."));
    return true;
}

// Autodetección unificada para "Modo USB" (Memoria USB exFAT/FAT32/NTFS/FAT o Android AOA)
bool ScanUnifiedUsb(AppState& st) {
    // Si el Android ya tiene una sesion AOA viva, re-escanear SIN desconectar
    if (st.mtpConnected && st.mtpDev.IsConnected()) {
        std::vector<usbaoa::AoaPkg> refreshedPkgs;
        std::string scanDiag;
        if (st.mtpDev.ScanWupPackages(refreshedPkgs, scanDiag)) {
            st.source = PkgSource::AndroidMtp;
            st.mtpPkgs = std::move(refreshedPkgs);
            st.selectedIdx = 0;
            st.scrollOffset = 0;
            st.statusIsError = false;
            st.statusIsSuccess = true;
            st.statusLine = std::string(wutlang::Tr("Android conectado (", "Android connected (")) + st.mtpDeviceName + ")";
            st.subStatusLine = st.mtpPkgs.empty()
                ? wutlang::Tr("Elige tu carpeta de juegos en la App Android.",
                              "Select your games folder in the Android App.")
                : (std::to_string(st.mtpPkgs.size()) +
                   wutlang::Tr(" juego(s) listo(s) en Android.", " game(s) ready on Android."));
            return true;
        }
        // Solo desconectar si la sesion anterior realmente murio (ej. se desconecto el cable)
        st.mtpDev.Disconnect();
        st.mtpPkgs.clear();
        st.mtpConnected = false;
        st.mtpDeviceName.clear();
    }

    st.usbFat.Unmount();
    st.usbPkgs.clear();
    st.usbFatConnected = false;
    st.usbFatDevPath.clear();

    st.mtpDev.Disconnect();
    st.mtpPkgs.clear();
    st.mtpConnected = false;
    st.mtpDeviceName.clear();

    // 1. Intentar primero Memoria USB (exFAT, FAT32, NTFS o FAT)
    if (st.mochaUnlocked && st.fsaRawHandle >= 0) {
        std::string devPath;
        std::string diag;
        if (st.usbFat.ProbeAndMount(st.fsaRawHandle, devPath, diag)) {
            st.source = PkgSource::UsbFat;
            st.usbFatConnected = true;
            st.usbFatDevPath = devPath;
            st.usbFat.ScanWupPackages(st.usbPkgs);
            st.selectedIdx = 0;
            st.scrollOffset = 0;
            st.statusIsError = false;
            st.statusIsSuccess = true;
            st.statusLine = std::string(wutlang::Tr("Memoria USB detectada (", "USB Drive detected (")) + st.usbFat.FsName() + ")";
            st.subStatusLine = st.usbPkgs.empty()
                ? wutlang::Tr("Copia tus carpetas de juegos en la Memoria USB.",
                              "Copy your game folders onto the USB Drive.")
                : (std::to_string(st.usbPkgs.size()) +
                   wutlang::Tr(" juego(s) listo(s) para instalar.", " game(s) ready to install."));
            return true;
        }
    }

    // 2. Si no hay Memoria USB, buscar Android por USB AOA
    std::string mtpName;
    std::string mtpDiag;
    if (st.mtpDev.ProbeAndConnect(mtpName, mtpDiag)) {
        st.source = PkgSource::AndroidMtp;
        st.mtpConnected = true;
        st.mtpDeviceName = mtpName;
        std::string scanDiag;
        st.mtpDev.ScanWupPackages(st.mtpPkgs, scanDiag);
        st.selectedIdx = 0;
        st.scrollOffset = 0;
        st.statusIsError = false;
        st.statusIsSuccess = true;
        st.statusLine = std::string(wutlang::Tr("Android conectado (", "Android connected (")) + mtpName + ")";
        st.subStatusLine = st.mtpPkgs.empty()
            ? wutlang::Tr("Pon tus juegos en /WiiU_Transfer o /Download de Android.",
                          "Place your games in /WiiU_Transfer or /Download on Android.")
            : (std::to_string(st.mtpPkgs.size()) +
               wutlang::Tr(" juego(s) listo(s) en Android.", " game(s) ready on Android."));
        return true;
    }

    st.source = PkgSource::UsbFat;
    st.statusIsError = true;
    st.statusIsSuccess = false;
    st.statusLine = wutlang::Tr("No se detecto Memoria USB ni Android por USB.",
                                "No USB Drive or Android device detected.");
    st.subStatusLine = !mtpDiag.empty()
        ? mtpDiag
        : wutlang::Tr("Soporta exFAT, FAT32, NTFS, FAT y Android. Pulsa [Y].",
                      "Supports exFAT, FAT32, NTFS, FAT & Android. Press [Y].");
    return false;
}

void FsaEnsureDirRecursive(FSAClientHandle fsa, const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' || i + 1 == path.size()) {
            std::string trimmed = cur;
            while (trimmed.size() > 1 && trimmed.back() == '/') trimmed.pop_back();
            if (trimmed.empty() || trimmed == "/" || trimmed == "/vol" ||
                trimmed == "/vol/storage_usb01" || trimmed == "/vol/storage_usb02" ||
                trimmed == "/vol/storage_mlc01") {
                continue;
            }
            FSAMakeDir(fsa, trimmed.c_str(), static_cast<FSMode>(0x666));
        }
    }
}

void FsaRemoveDirRecursive(FSAClientHandle fsa, const std::string& path) {
    FSADirectoryHandle dh = 0;
    if (FSAOpenDir(fsa, path.c_str(), &dh) < 0) return;

    FSDirectoryEntry entry{};
    while (FSAReadDir(fsa, dh, &entry) == 0) {
        if (std::strcmp(entry.name, ".") == 0 || std::strcmp(entry.name, "..") == 0) {
            continue;
        }
        std::string child = path + "/" + entry.name;
        if ((entry.info.flags & FS_STAT_DIRECTORY) != 0) {
            FsaRemoveDirRecursive(fsa, child);
        } else {
            FSARemove(fsa, child.c_str());
        }
    }
    FSACloseDir(fsa, dh);
    FSARemove(fsa, path.c_str());
}

bool TryReadFixedIp(std::string& outIp) {
    FILE* fp = std::fopen(SERVER_IP_CFG, "rb");
    if (!fp) return false;
    char buf[64]{};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    if (n == 0) return false;
    std::string s(buf, n);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) {
        s.pop_back();
    }
    if (s.empty()) return false;
    outIp = s;
    return true;
}

bool SaveFixedIp(const std::string& ip) {
    EnsureDirRecursive("fs:/vol/external01/wiiu/apps/WiiU_Transfer");
    FILE* fp = std::fopen(SERVER_IP_CFG, "wb");
    if (!fp) return false;
    std::fwrite(ip.data(), 1, ip.size(), fp);
    std::fwrite("\n", 1, 1, fp);
    std::fclose(fp);
    return true;
}

bool DiscoverServer(AppState& st) {
    st.connected = false;
    st.serverIp.clear();
    st.serverHost.clear();

    std::string fixedIp;
    if (TryReadFixedIp(fixedIp)) {
        int ts = ConnectTcp(fixedIp, NETFSA_TCP_PORT);
        if (ts >= 0) {
            NetFsaHeader resp{};
            bool ok = SendCmdAndHeader(ts, NETFSA_CMD_PING, nullptr, 0, resp);
            if (ok && resp.payloadLen > 0 && resp.payloadLen < 64) {
                char dummy[64];
                RecvExact(ts, dummy, resp.payloadLen);
            }
            close(ts);
            if (ok && resp.cmdOrStatus == NETFSA_OK) {
                st.connected = true;
                st.serverIp = fixedIp;
                st.serverHost = "IP Manual";
                st.serverPort = NETFSA_TCP_PORT;
                return true;
            }
        }
    }

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return false;

    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));

    const char* msg = "NETFSA_DISCOVER";
    uint32_t myIp = 0;
    bool hasMyIp = NNResult_IsSuccess(ACGetAssignedAddress(&myIp)) && myIp != 0;

    auto sendDiscoveryBurst = [&]() {
        if (hasMyIp) {
            sockaddr_in subBcast{};
            subBcast.sin_family = AF_INET;
            subBcast.sin_port = htons(NETFSA_UDP_PORT);
            subBcast.sin_addr.s_addr = (myIp & 0xFFFFFF00U) | 0x000000FFU;
            sendto(sock, msg, std::strlen(msg), 0, reinterpret_cast<sockaddr*>(&subBcast), sizeof(subBcast));
        }
        sockaddr_in globBcast{};
        globBcast.sin_family = AF_INET;
        globBcast.sin_port = htons(NETFSA_UDP_PORT);
        globBcast.sin_addr.s_addr = INADDR_BROADCAST;
        sendto(sock, msg, std::strlen(msg), 0, reinterpret_cast<sockaddr*>(&globBcast), sizeof(globBcast));
    };

    sendDiscoveryBurst();
    OSTime waitStart = OSGetSystemTime();
    OSTime lastBurst = waitStart;
    while (OSTicksToMilliseconds(OSGetSystemTime() - waitStart) < 2200) {
        if (!WHBProcIsRunning()) {
            close(sock);
            return false;
        }
        if (gAudioMgr) gAudioMgr->Update(true);
        OSTime now = OSGetSystemTime();
        if (OSTicksToMilliseconds(now - lastBurst) >= 450) {
            lastBurst = now;
            sendDiscoveryBurst();
        }
        struct pollfd pfd{sock, POLLIN, 0};
        int pr = poll(&pfd, 1, 40);
        if (pr > 0) {
            char buf[256]{};
            sockaddr_in from{};
            socklen_t fromLen = sizeof(from);
            ssize_t n = recvfrom(sock, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
            if (n > 0 && std::strncmp(buf, "NETFSA_HERE|", 12) == 0) {
                st.serverIp = inet_ntoa(from.sin_addr);
                std::string rest(buf + 12);
                size_t bar = rest.find('|');
                if (bar != std::string::npos) {
                    st.serverHost = rest.substr(0, bar);
                    int p = std::atoi(rest.substr(bar + 1).c_str());
                    st.serverPort = (p > 0 && p < 65536) ? static_cast<uint16_t>(p) : NETFSA_TCP_PORT;
                } else {
                    st.serverHost = rest;
                    st.serverPort = NETFSA_TCP_PORT;
                }
                st.connected = true;
                break;
            }
        } else if (pr < 0 && errno != EINTR && errno != EAGAIN) {
            break;
        }
    }

    close(sock);
    return st.connected;
}

bool FetchDirectoryEntries(int sock,
                           const std::string& subDir,
                           std::string& outBody,
                           NetCancelCtx* ctx = nullptr) {
    NetFsaHeader resp{};
    if (!SendCmdAndHeader(sock, NETFSA_CMD_LIST, subDir.data(),
                          static_cast<uint32_t>(subDir.size()), resp, ctx)) {
        return false;
    }
    if (resp.cmdOrStatus != NETFSA_OK) return false;
    outBody.assign(resp.payloadLen, '\0');
    if (resp.payloadLen > 0) {
        if (!RecvExact(sock, outBody.data(), resp.payloadLen, 10000, ctx)) return false;
    }
    return true;
}

bool FetchPackageList(AppState& st) {
    st.pkgs.clear();
    if (!st.connected) return false;

    int sock = ConnectTcp(st.serverIp, st.serverPort);
    if (sock < 0) {
        st.connected = false;
        return false;
    }

    std::string body;
    bool ok = FetchDirectoryEntries(sock, "", body);
    close(sock);
    if (!ok) return false;

    std::istringstream iss(body);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.size() < 3 || line[0] != 'D') continue;
        std::istringstream ls(line);
        std::string kind, name, sz, cnt;
        std::getline(ls, kind, '|');
        std::getline(ls, name, '|');
        std::getline(ls, sz, '|');
        std::getline(ls, cnt, '|');

        RemotePkg p;
        p.name = name;
        p.totalBytes = std::strtoull(sz.c_str(), nullptr, 10);
        p.fileCount = std::atoi(cnt.c_str());
        st.pkgs.push_back(std::move(p));
    }
    st.selectedIdx = 0;
    st.scrollOffset = 0;
    return true;
}

bool CollectRemoteFilesRecursive(int sock,
                                 const std::string& pkgRoot,
                                 const std::string& subRel,
                                 std::vector<RemoteFile>& outFiles,
                                 NetCancelCtx* ctx = nullptr) {
    if (!CheckNetAlive(ctx)) return false;

    std::string query = subRel.empty() ? pkgRoot : (pkgRoot + "/" + subRel);
    std::string body;
    if (!FetchDirectoryEntries(sock, query, body, ctx)) return false;

    std::istringstream iss(body);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.size() < 3) continue;
        std::istringstream ls(line);
        std::string kind, name, sz, cnt;
        std::getline(ls, kind, '|');
        std::getline(ls, name, '|');
        std::getline(ls, sz, '|');
        std::getline(ls, cnt, '|');

        std::string nextSub = subRel.empty() ? name : (subRel + "/" + name);
        if (kind == "D") {
            if (!CollectRemoteFilesRecursive(sock, pkgRoot, nextSub, outFiles, ctx)) return false;
        } else if (kind == "F") {
            RemoteFile rf;
            rf.relPath = pkgRoot + "/" + nextSub;
            rf.subPath = nextSub;
            rf.size = std::strtoull(sz.c_str(), nullptr, 10);
            outFiles.push_back(std::move(rf));
        }
    }
    return true;
}

void DrawHomeUI(wutui::UiCanvas& ui, const AppState& st) {
    ui.Clear(wutui::COL_BG);

    // 1. Header
    ui.FillRect(0, 0, wutui::LOGICAL_W, 96, wutui::COL_HEADER);
    ui.FillRect(0, 94, wutui::LOGICAL_W, 2, wutui::COL_CYAN);
    ui.DrawGamepadIcon(28, 10);
    ui.DrawText(146, 16, "Wii U Transfer Tools", wutui::COL_WHITE, wutui::FontId::Header);
    ui.DrawText(146, 58, wutlang::Tr("por El Diuca  *  Ver. 2.0.9", "by El Diuca  *  Ver. 2.0.9"),
                wutui::COL_CYAN_SUB, wutui::FontId::Body, 400);

    // Musica [R-Stick] (x=810..936)
    bool musicOn = (gAudioMgr != nullptr) && !gAudioMgr->IsMuted();
    ui.FillRoundedRect(810, 24, 126, 48, 24, musicOn ? wutui::COL_PILL_OFF : wutui::COL_RED_DARK);
    ui.DrawRoundedOutline(810, 24, 126, 48, 24, 2, musicOn ? wutui::COL_CYAN : wutui::COL_RED);
    ui.DrawTextCentered(810, 24, 126, 48,
                        musicOn ? wutlang::Tr("Musica: SI", "Music: ON")
                                : wutlang::Tr("Musica: NO", "Music: OFF"),
                        wutui::COL_WHITE, wutui::FontId::Small);

    // Idioma [L-Stick] (x=946..1040)
    ui.FillRoundedRect(946, 24, 94, 48, 24, wutui::COL_PILL_OFF);
    ui.DrawRoundedOutline(946, 24, 94, 48, 24, 2, wutui::COL_CYAN);
    ui.DrawTextCentered(946, 24, 94, 48, wutlang::IsEnglish() ? "EN | es" : "ES | en",
                        wutui::COL_CYAN_DK, wutui::FontId::Small);

    // Espacio libre rapido (x=1050..1256)
    std::string spBadge = st.mochaUnlocked
        ? (st.usbAvailable
            ? ("USB: " + wutui::UiCanvas::FormatBytes(st.usbFreeBytes))
            : ("NAND: " + wutui::UiCanvas::FormatBytes(st.nandFreeBytes)))
        : ("SD: " + wutui::UiCanvas::FormatBytes(st.sdFreeBytes));
    ui.FillRoundedRect(1050, 24, 206, 48, 24, wutui::COL_GREEN);
    ui.DrawTextCentered(1050, 24, 206, 48, spBadge, wutui::COL_WHITE, wutui::FontId::Small);

    // 2. Titulo central
    ui.DrawTextCentered(0, 110, wutui::LOGICAL_W, 38,
                        wutlang::Tr("Elige desde donde quieres instalar tus juegos",
                                    "Choose where to install your games from"),
                        wutui::COL_WHITE, wutui::FontId::Header);
    ui.DrawTextCentered(0, 152, wutui::LOGICAL_W, 28,
                        wutlang::Tr("Usa la cruceta [D-Pad] + [A] o toca una opcion en el GamePad",
                                    "Use [D-Pad] + [A] or tap any option on the GamePad"),
                        wutui::COL_MUTED, wutui::FontId::Body);

    // 3. Cuadricula 2x2 de los 4 modos
    struct ModeCardDef {
        int x, y;
        const char* titleEs;
        const char* titleEn;
        const char* subEs;
        const char* subEn;
        const char* descEs;
        const char* descEn;
    };
    const ModeCardDef cards[4] = {
        {64,  198, "Modo SD",      "SD Mode",
                   "Tarjeta SD (como WUP Installer GX2)", "SD Card (like WUP Installer GX2)",
                   "Lee carpetas WUP en SD:/install/ e instala a USB o Consola.", "Reads WUP folders in SD:/install/ and installs to USB or NAND."},
        {656, 198, "Modo USB",     "USB Mode",
                   "Memoria USB (exFAT / FAT32 / NTFS / FAT)", "USB Drive (exFAT / FAT32 / NTFS / FAT)",
                   "Conecta tu Memoria USB frontal. Sin usar espacio en tu SD.", "Plug your USB Drive into front USB. Zero SD space needed."},
        {64,  424, "Modo Android", "Android Mode",
                   "Cable USB directo (AOA) sin Depuracion", "Direct USB Cable (AOA), no Debugging",
                   "Conecta tu Android por cable USB y transfiere directo.", "Plug your Android via USB cable and transfer directly."},
        {656, 424, "Modo Red",     "Network Mode",
                   "Wi-Fi / LAN desde PC Windows o Android", "Wi-Fi / LAN from Windows PC or Android",
                   "Deteccion automatica o ingreso de IP Manual en pantalla.", "Auto-discovery or on-screen Manual IP entry."}
    };

    for (int i = 0; i < 4; ++i) {
        const auto& c = cards[i];
        bool sel = (st.homeIdx == i);
        ui.FillRoundedRect(c.x, c.y, 560, 206, 20, sel ? wutui::COL_CYAN_LT : wutui::COL_CARD);
        ui.DrawRoundedOutline(c.x, c.y, 560, 206, 20, sel ? 3 : 2, sel ? wutui::COL_CYAN : wutui::COL_BORDER);

        // Caja icono
        ui.FillRoundedRect(c.x + 26, c.y + 30, 88, 88, 16, wutui::COL_BOX_SOFT);
        ui.DrawRoundedOutline(c.x + 26, c.y + 30, 88, 88, 16, 2, sel ? wutui::COL_CYAN : wutui::COL_BORDER);
        uint32_t icol = sel ? wutui::COL_CYAN_DK : wutui::COL_CYAN;
        if (i == 0) ui.DrawSdCardIcon(c.x + 38, c.y + 42, icol);
        else if (i == 1) ui.DrawUsbDriveIcon(c.x + 38, c.y + 42, icol);
        else if (i == 2) ui.DrawAndroidIcon(c.x + 38, c.y + 42, icol);
        else ui.DrawWifiIcon(c.x + 38, c.y + 42, icol);

        ui.DrawText(c.x + 132, c.y + 30, wutlang::Tr(c.titleEs, c.titleEn), wutui::COL_WHITE, wutui::FontId::Header, 280);
        ui.DrawText(c.x + 132, c.y + 74, wutlang::Tr(c.subEs, c.subEn),
                    sel ? wutui::COL_CYAN_DK : wutui::COL_CYAN_SUB, wutui::FontId::Small, 405);
        ui.DrawText(c.x + 26, c.y + 144, wutlang::Tr(c.descEs, c.descEn),
                    sel ? wutui::COL_TEXT : wutui::COL_MUTED, wutui::FontId::Small, 508);

        if (sel) {
            ui.FillRoundedRect(c.x + 420, c.y + 30, 116, 36, 18, wutui::COL_CYAN);
            ui.DrawTextCentered(c.x + 420, c.y + 30, 116, 36, wutlang::Tr("Entrar [A]", "Open [A]"),
                                wutui::COL_WHITE, wutui::FontId::Small);
        }
    }

    // 4. Footer
    ui.FillRect(0, 668, wutui::LOGICAL_W, 52, wutui::COL_FOOTER);
    ui.DrawTextCentered(0, 668, wutui::LOGICAL_W, 52,
                        wutlang::Tr("[Cruceta] Elegir modo   |   [A] o Tocar: Entrar   |   [L-Stick] Idioma   |   [R-Stick] Musica   |   [+] Salir",
                                    "[D-Pad] Choose mode   |   [A] or Tap: Open   |   [L-Stick] Lang   |   [R-Stick] Music   |   [+] Exit"),
                        wutui::COL_MUTED, wutui::FontId::Small);
    ui.Present();
}

void DrawIpKeypadUI(wutui::UiCanvas& ui, const AppState& st) {
    ui.Clear(wutui::COL_BG);
    ui.FillRect(0, 0, wutui::LOGICAL_W, 96, wutui::COL_HEADER);
    ui.FillRect(0, 94, wutui::LOGICAL_W, 2, wutui::COL_CYAN);
    ui.DrawTextCentered(0, 0, wutui::LOGICAL_W, 94,
                        wutlang::Tr("Ingresar IP Manual (PC o Android)", "Enter Manual IP (PC or Android)"),
                        wutui::COL_WHITE, wutui::FontId::Header);

    // Tarjeta centrada (x=340..940, y=120..638)
    ui.FillRoundedRect(340, 120, 600, 518, 20, wutui::COL_CARD);
    ui.DrawRoundedOutline(340, 120, 600, 518, 20, 2, wutui::COL_CYAN);

    // Campo de texto IP
    ui.FillRoundedRect(380, 148, 520, 64, 14, wutui::COL_BOX_SOFT);
    ui.DrawRoundedOutline(380, 148, 520, 64, 14, 2, wutui::COL_CYAN);
    std::string disp = st.ipEditBuf.empty() ? "192.168.1.100" : st.ipEditBuf;
    ui.DrawTextCentered(380, 148, 520, 64, disp,
                        st.ipEditBuf.empty() ? wutui::COL_MUTED : wutui::COL_WHITE, wutui::FontId::Header);

    // Teclado 3x5 (indices 0..14)
    const char* keys[15] = {
        "1", "2", "3",
        "4", "5", "6",
        "7", "8", "9",
        ".", "0", "DEL",
        "CANCEL", "CLEAR", "OK"
    };
    for (int i = 0; i < 15; ++i) {
        int r = i / 3;
        int c = i % 3;
        int kx = 380 + c * 178;
        int ky = 232 + r * 76;
        bool sel = (st.ipKeyIdx == i);
        uint32_t bg = (i == 14) ? wutui::COL_GREEN
                    : (i == 12 ? wutui::COL_RED_DARK : (sel ? wutui::COL_CYAN_LT : wutui::COL_BTN_OFF));
        ui.FillRoundedRect(kx, ky, 164, 62, 12, bg);
        ui.DrawRoundedOutline(kx, ky, 164, 62, 12, sel ? 3 : 1, sel ? wutui::COL_CYAN : wutui::COL_BORDER);
        const char* lbl = keys[i];
        if (i == 11) lbl = wutlang::Tr("Borrar", "Back");
        else if (i == 12) lbl = wutlang::Tr("Cancelar [B]", "Cancel [B]");
        else if (i == 13) lbl = wutlang::Tr("Limpiar", "Clear");
        else if (i == 14) lbl = wutlang::Tr("Conectar", "Connect");
        ui.DrawTextCentered(kx, ky, 164, 62, lbl, wutui::COL_WHITE, wutui::FontId::Body);
    }

    ui.FillRect(0, 668, wutui::LOGICAL_W, 52, wutui::COL_FOOTER);
    ui.DrawTextCentered(0, 668, wutui::LOGICAL_W, 52,
                        wutlang::Tr("Toca los numeros en el GamePad o usa [Cruceta] + [A]   |   [B] Volver",
                                    "Tap numbers on GamePad or use [D-Pad] + [A]   |   [B] Back"),
                        wutui::COL_MUTED, wutui::FontId::Small);
    ui.Present();
}

void DrawUI(wutui::UiCanvas& ui, const AppState& st) {
    if (st.screen == ScreenMode::HomeSelector) {
        DrawHomeUI(ui, st);
        return;
    }
    if (st.screen == ScreenMode::IpKeypad) {
        DrawIpKeypadUI(ui, st);
        return;
    }

    ui.Clear(wutui::COL_BG);
    bool fromSd  = (st.source == PkgSource::SdCard);
    bool fromUsb = (st.source == PkgSource::UsbFat);
    bool fromMtp = (st.source == PkgSource::AndroidMtp);
    bool fromNet = (st.source == PkgSource::NetworkPc);
    int pkgCount = st.ActivePkgCount();
    int markedCount = st.MarkedCount();

    // 1. Header con boton "<- Cambiar Modo [B]" + Insignia del modo activo (0..96)
    ui.FillRect(0, 0, wutui::LOGICAL_W, 96, wutui::COL_HEADER);
    ui.FillRect(0, 94, wutui::LOGICAL_W, 2, wutui::COL_CYAN);

    // Boton <- Cambiar Modo [B] (x=24..242)
    ui.FillRoundedRect(24, 22, 218, 52, 24, st.installing ? wutui::COL_BTN_OFF : wutui::COL_CYAN_LT);
    ui.DrawRoundedOutline(24, 22, 218, 52, 24, 2, st.installing ? wutui::COL_BORDER : wutui::COL_CYAN);
    ui.DrawTextCentered(24, 22, 218, 52, wutlang::Tr("< Cambiar Modo [B]", "< Change Mode [B]"),
                        st.installing ? wutui::COL_MUTED : wutui::COL_WHITE, wutui::FontId::Small);

    // Badge del modo activo (x=254..414)
    const char* modeBadge = fromSd
        ? wutlang::Tr("Modo SD", "SD Mode")
        : (fromUsb ? wutlang::Tr("Modo USB", "USB Mode")
                   : (fromMtp ? wutlang::Tr("Modo Android", "Android Mode")
                              : wutlang::Tr("Modo Red", "Net Mode")));
    ui.FillRoundedRect(254, 22, 160, 52, 24, wutui::COL_CYAN);
    ui.DrawTextCentered(254, 22, 160, 52, modeBadge, wutui::COL_WHITE, wutui::FontId::Body);

    ui.DrawText(430, 18, "Wii U Transfer Tools", wutui::COL_WHITE, wutui::FontId::Title, 368);
    const char* subModeHint = fromSd
        ? "SD:/install/  *  Ver. 2.0.9"
        : wutlang::Tr("por El Diuca  *  Ver. 2.0.9", "by El Diuca  *  Ver. 2.0.9");
    ui.DrawText(430, 54, subModeHint, wutui::COL_CYAN_SUB, wutui::FontId::Small, 368);

    // Boton de Musica [R-Stick] o tactil (x=810..936)
    bool musicOn = (gAudioMgr != nullptr) && !gAudioMgr->IsMuted();
    ui.FillRoundedRect(810, 24, 126, 48, 24, musicOn ? wutui::COL_PILL_OFF : wutui::COL_RED_DARK);
    ui.DrawRoundedOutline(810, 24, 126, 48, 24, 2, musicOn ? wutui::COL_CYAN : wutui::COL_RED);
    ui.DrawTextCentered(810, 24, 126, 48,
                        musicOn ? wutlang::Tr("Musica: SI", "Music: ON")
                                : wutlang::Tr("Musica: NO", "Music: OFF"),
                        wutui::COL_WHITE, wutui::FontId::Small);

    // Boton sutil de Idioma [L-Stick] o tactil (x=946..1040)
    ui.FillRoundedRect(946, 24, 94, 48, 24, wutui::COL_PILL_OFF);
    ui.DrawRoundedOutline(946, 24, 94, 48, 24, 2, wutui::COL_CYAN);
    ui.DrawTextCentered(946, 24, 94, 48, wutlang::IsEnglish() ? "EN | es" : "ES | en",
                        wutui::COL_CYAN_DK, wutui::FontId::Small);

    // Pildora de estado derecha (x=1050..1256)
    const int px = 1050;
    const int pw = 206;
    if (fromSd) {
        ui.FillRoundedRect(px, 24, pw, 48, 24, st.sdMounted ? wutui::COL_GREEN : wutui::COL_PILL_OFF);
        ui.DrawTextCentered(px, 24, pw, 48,
                            st.sdMounted ? wutlang::Tr("Tarjeta SD Lista", "SD Card Ready")
                                         : wutlang::Tr("Sin SD [Y]", "No SD [Y]"),
                            wutui::COL_WHITE, wutui::FontId::Small);
    } else if (fromUsb) {
        if (st.usbFatConnected) {
            ui.FillRoundedRect(px, 24, pw, 48, 24, wutui::COL_GREEN);
            ui.DrawTextCentered(px, 24, pw, 48, wutlang::Tr("Memoria USB Lista", "USB Drive Ready"),
                                wutui::COL_WHITE, wutui::FontId::Small);
        } else {
            ui.FillRoundedRect(px, 24, pw, 48, 24, wutui::COL_PILL_OFF);
            ui.DrawTextCentered(px, 24, pw, 48, wutlang::Tr("Sin USB [Y] Buscar", "No USB [Y] Scan"),
                                wutui::COL_WHITE, wutui::FontId::Small);
        }
    } else if (fromMtp) {
        if (st.mtpConnected) {
            ui.FillRoundedRect(px, 24, pw, 48, 24, wutui::COL_GREEN);
            ui.DrawTextCentered(px, 24, pw, 48, wutlang::Tr("Android Conectado", "Android Connected"),
                                wutui::COL_WHITE, wutui::FontId::Small);
        } else {
            ui.FillRoundedRect(px, 24, pw, 48, 24, wutui::COL_PILL_OFF);
            ui.DrawTextCentered(px, 24, pw, 48, wutlang::Tr("Sin Android [Y]", "No Android [Y]"),
                                wutui::COL_WHITE, wutui::FontId::Small);
        }
    } else {
        if (st.connected) {
            std::string pill = std::string(wutlang::Tr("Red: ", "Net: ")) + st.serverIp;
            ui.FillRoundedRect(px, 24, pw, 48, 24, wutui::COL_GREEN);
            ui.DrawTextCentered(px, 24, pw, 48, pill, wutui::COL_WHITE, wutui::FontId::Small);
        } else {
            ui.FillRoundedRect(px, 24, pw, 48, 24, wutui::COL_PILL_OFF);
            ui.DrawTextCentered(px, 24, pw, 48, wutlang::Tr("Sin Red [Y] Buscar", "No Net [Y] Scan"),
                                wutui::COL_WHITE, wutui::FontId::Small);
        }
    }

    // 2. Panel Izquierdo: Lista de Juegos (x=36, y=120, w=594, h=530)
    ui.FillRoundedRect(36, 120, 594, 530, 20, wutui::COL_CARD);
    ui.DrawRoundedOutline(36, 120, 594, 530, 20, 2, wutui::COL_BORDER);

    char hdrBuf[64];
    if (fromSd) {
        std::snprintf(hdrBuf, sizeof(hdrBuf), wutlang::Tr("Juegos en SD (%d)", "Games on SD (%d)"), pkgCount);
    } else if (fromUsb) {
        std::snprintf(hdrBuf, sizeof(hdrBuf), wutlang::Tr("Juegos en USB (%d)", "Games on USB (%d)"), pkgCount);
    } else if (fromMtp) {
        std::snprintf(hdrBuf, sizeof(hdrBuf), wutlang::Tr("Juegos en Android (%d)", "Games on Android (%d)"), pkgCount);
    } else {
        std::snprintf(hdrBuf, sizeof(hdrBuf), wutlang::Tr("Juegos en Red (%d)", "Network Games (%d)"), pkgCount);
    }
    ui.DrawText(60, 140, hdrBuf, wutui::COL_TEXT, wutui::FontId::Title, 345);

    if (pkgCount > 0) {
        bool allMarked = (markedCount == pkgCount);
        ui.FillRoundedRect(414, 134, 96, 34, 10, allMarked ? wutui::COL_CYAN_LT : wutui::COL_BTN_OFF);
        ui.DrawRoundedOutline(414, 134, 96, 34, 10, allMarked ? 2 : 1,
                              allMarked ? wutui::COL_CYAN : wutui::COL_BORDER);
        ui.DrawTextCentered(414, 134, 96, 34,
                            allMarked ? wutlang::Tr("Limpiar", "Clear") : wutlang::Tr("Todos", "All"),
                            allMarked ? wutui::COL_CYAN_DK : wutui::COL_TEXT, wutui::FontId::Small);
    }

    if (pkgCount > 4) {
        bool canUp = (st.scrollOffset > 0);
        bool canDown = (st.scrollOffset + 4 < pkgCount);

        ui.FillRoundedRect(520, 134, 38, 34, 10, canUp ? wutui::COL_CYAN_LT : wutui::COL_BTN_OFF);
        ui.DrawRoundedOutline(520, 134, 38, 34, 10, canUp ? 2 : 1,
                              canUp ? wutui::COL_CYAN : wutui::COL_BORDER);
        ui.FillTriangleUp(539, 146, 7, 10, canUp ? wutui::COL_CYAN_DK : wutui::COL_MUTED);

        ui.FillRoundedRect(566, 134, 38, 34, 10, canDown ? wutui::COL_CYAN_LT : wutui::COL_BTN_OFF);
        ui.DrawRoundedOutline(566, 134, 38, 34, 10, canDown ? 2 : 1,
                              canDown ? wutui::COL_CYAN : wutui::COL_BORDER);
        ui.FillTriangleDown(585, 146, 7, 10, canDown ? wutui::COL_CYAN_DK : wutui::COL_MUTED);
    }

    constexpr int kMaxVisible = 4;
    if (pkgCount == 0) {
        if (fromSd) {
            ui.DrawText(60, 210, wutlang::Tr("No se encontraron juegos en SD:/install/", "No games found in SD:/install/"),
                        wutui::COL_MUTED, wutui::FontId::Body);
            ui.DrawText(60, 244, wutlang::Tr("Copia carpetas WUP en SD:/install/ y pulsa [Y].",
                                             "Copy WUP folders to SD:/install/ and press [Y]."),
                        wutui::COL_MUTED, wutui::FontId::Body);
        } else if (fromNet) {
            ui.DrawText(60, 210, st.connected
                ? wutlang::Tr("No hay juegos en la carpeta compartida.", "No games in shared folder.")
                : wutlang::Tr("Abre el programa en tu PC o App en tu Android", "Open the PC program or Android App"),
                wutui::COL_MUTED, wutui::FontId::Body);
            ui.DrawText(60, 244, st.connected
                ? wutlang::Tr("Agrega tus juegos y pulsa [Y] para actualizar.", "Add your games and press [Y] to refresh.")
                : wutlang::Tr("y pulsa [Y] para buscar o [X] para IP Manual.", "and press [Y] to scan or [X] for Manual IP."),
                wutui::COL_MUTED, wutui::FontId::Body);
        } else if (fromMtp) {
            ui.DrawText(60, 210, st.mtpConnected
                ? wutlang::Tr("No se encontraron juegos en tu Android.", "No games found on your Android.")
                : wutlang::Tr("Conecta tu Android al puerto USB frontal", "Connect your Android to the front USB port"),
                wutui::COL_MUTED, wutui::FontId::Body);
            ui.DrawText(60, 244, st.mtpConnected
                ? wutlang::Tr("Agrega juegos en la App Android y pulsa [Y].", "Add games in the Android App and press [Y].")
                : wutlang::Tr("con la App abierta (deteccion automatica).", "with the App open (auto-detected)."),
                wutui::COL_MUTED, wutui::FontId::Body);
        } else {
            ui.DrawText(60, 210, st.usbFatConnected
                ? wutlang::Tr("No se encontraron juegos en la Memoria USB.", "No games found on the USB Drive.")
                : wutlang::Tr("Conecta tu Memoria USB al puerto USB frontal", "Connect your USB Drive to the front USB port"),
                wutui::COL_MUTED, wutui::FontId::Body);
            ui.DrawText(60, 244, st.usbFatConnected
                ? wutlang::Tr("Copia tus carpetas WUP en el USB y pulsa [Y].", "Copy WUP folders to USB and press [Y].")
                : wutlang::Tr("Formatos: exFAT, FAT32, NTFS, FAT (deteccion auto).", "Formats: exFAT, FAT32, NTFS, FAT (auto-detected)."),
                wutui::COL_MUTED, wutui::FontId::Body);
        }
    } else {
        for (int i = 0; i < kMaxVisible; ++i) {
            int idx = st.scrollOffset + i;
            if (idx >= pkgCount) break;

            const std::string& pName = st.PkgName(idx);
            uint64_t pBytes = st.PkgTotalBytes(idx);
            bool marked = st.IsMarked(idx);

            int cy = 186 + i * 112;
            bool sel = (idx == st.selectedIdx);

            uint32_t cardFill = sel ? wutui::COL_CYAN_LT : wutui::COL_CARD_ALT;
            uint32_t cardOut  = sel ? wutui::COL_CYAN : (marked ? wutui::COL_CYAN_DK : wutui::COL_BORDER);
            ui.FillRoundedRect(60, cy, 546, 98, 14, cardFill);
            ui.DrawRoundedOutline(60, cy, 546, 98, 14, sel ? 3 : 2, cardOut);

            if (marked) {
                ui.FillRoundedRect(74, cy + 35, 28, 28, 7, wutui::COL_CYAN);
                ui.DrawCheckmark(74, cy + 35, 28, wutui::COL_WHITE);
            } else {
                ui.FillRoundedRect(74, cy + 35, 28, 28, 7, wutui::COL_BOX_SOFT);
                ui.DrawRoundedOutline(74, cy + 35, 28, 28, 7, 2,
                                      sel ? wutui::COL_CYAN : wutui::COL_BORDER);
            }

            ui.DrawText(114, cy + 16, pName, wutui::COL_TEXT, wutui::FontId::Title, 474);
            char sub[96];
            std::snprintf(sub, sizeof(sub), wutlang::Tr("%s  *  Listo para instalar", "%s  *  Ready to install"),
                          wutui::UiCanvas::FormatBytes(pBytes).c_str());
            ui.DrawText(114, cy + 54, sub, sel ? wutui::COL_CYAN_DK : wutui::COL_MUTED, wutui::FontId::Body, 474);
        }
    }

    // 3. Panel Derecho: Opciones de instalacion (x=650, y=120, w=594, h=530)
    ui.FillRoundedRect(650, 120, 594, 530, 20, wutui::COL_CARD);
    ui.DrawRoundedOutline(650, 120, 594, 530, 20, 2, wutui::COL_BORDER);

    ui.DrawTextCentered(650, 130, 594, 32, wutlang::Tr("Opciones de instalacion", "Install options"),
                        wutui::COL_TEXT, wutui::FontId::Title);

    // Caja resumen centrada (y=168..268)
    ui.FillRoundedRect(678, 168, 538, 100, 14, wutui::COL_BOX_SOFT);
    ui.DrawRoundedOutline(678, 168, 538, 100, 14, 1, wutui::COL_BORDER);
    if (markedCount > 0) {
        std::string mTitle = std::to_string(markedCount) +
                             (markedCount == 1
                                 ? wutlang::Tr(" juego seleccionado (", " game selected (")
                                 : wutlang::Tr(" juegos seleccionados (", " games selected (")) +
                             wutui::UiCanvas::FormatBytes(st.MarkedTotalBytes()) + ")";
        ui.DrawTextCentered(688, 174, 518, 28, mTitle, wutui::COL_CYAN_DK, wutui::FontId::Title);
    } else if (pkgCount > 0 && st.selectedIdx >= 0 && st.selectedIdx < pkgCount) {
        const std::string& pName = st.PkgName(st.selectedIdx);
        uint64_t pBytes = st.PkgTotalBytes(st.selectedIdx);
        std::string sTitle = pName + " (" + wutui::UiCanvas::FormatBytes(pBytes) + ")";
        ui.DrawTextCentered(688, 174, 518, 28, sTitle, wutui::COL_CYAN_DK, wutui::FontId::Body);
    } else {
        ui.DrawTextCentered(688, 174, 518, 28, wutlang::Tr("Ningun juego seleccionado", "No game selected"),
                            wutui::COL_MUTED, wutui::FontId::Body);
    }

    std::string usbStr = st.mochaUnlocked
        ? (st.usbAvailable ? wutui::UiCanvas::FormatBytes(st.usbFreeBytes) : wutlang::Tr("No conectado", "Not connected"))
        : "?";
    std::string nandStr = st.mochaUnlocked ? wutui::UiCanvas::FormatBytes(st.nandFreeBytes) : "?";
    ui.DrawTextCentered(688, 208, 518, 22,
                        std::string(wutlang::Tr("Espacio libre  *  Disco USB: ", "Free space  *  USB Drive: ")) +
                        usbStr + wutlang::Tr("  |  Consola: ", "  |  NAND: ") + nandStr,
                        wutui::COL_TEXT, wutui::FontId::Small);

    std::string sdStr = std::string(wutlang::Tr("Tarjeta SD: ", "SD Card: ")) +
                        wutui::UiCanvas::FormatBytes(st.sdFreeBytes) +
                        wutlang::Tr(" libres", " free");
    ui.DrawTextCentered(688, 234, 518, 22, sdStr, wutui::COL_GREEN_HI, wutui::FontId::Small);

    // Donde guardar (Disco USB vs Memoria Consola) (y=276..342)
    ui.DrawText(678, 276, wutlang::Tr("Donde guardar [Izq / Der]:", "Save to [Left / Right]:"),
                wutui::COL_MUTED, wutui::FontId::Small);

    ui.FillRoundedRect(678, 298, 260, 42, 21, st.targetUsb ? wutui::COL_CYAN_LT : wutui::COL_BTN_OFF);
    if (st.targetUsb) ui.DrawRoundedOutline(678, 298, 260, 42, 21, 3, wutui::COL_CYAN);
    ui.DrawTextCentered(678, 298, 260, 42, wutlang::Tr("Disco USB", "USB Storage"),
                        st.targetUsb ? wutui::COL_WHITE : wutui::COL_MUTED, wutui::FontId::Body);

    ui.FillRoundedRect(956, 298, 260, 42, 21, !st.targetUsb ? wutui::COL_CYAN_LT : wutui::COL_BTN_OFF);
    if (!st.targetUsb) ui.DrawRoundedOutline(956, 298, 260, 42, 21, 3, wutui::COL_CYAN);
    ui.DrawTextCentered(956, 298, 260, 42, wutlang::Tr("Memoria Consola", "Console NAND"),
                        !st.targetUsb ? wutui::COL_WHITE : wutui::COL_MUTED, wutui::FontId::Body);

    // En Modo SD ocultar Metodo de copia (instalacion directa desde SD)
    if (!fromSd) {
        ui.DrawText(678, 352, wutlang::Tr("Metodo de copia [L / R]:", "Copy method [L / R]:"),
                    wutui::COL_MUTED, wutui::FontId::Small);
        bool isMocha = (st.mode == TransferMode::NetFsaMocha);
        const char* modeLabel = isMocha
            ? wutlang::Tr("Directo (Sin usar tarjeta SD)", "Direct (No SD card needed)")
            : wutlang::Tr("Usando tarjeta SD temporal", "Using temporary SD card");

        ui.FillRoundedRect(868, 347, 348, 32, 16, isMocha ? wutui::COL_CYAN_LT : wutui::COL_CARD_ALT);
        ui.DrawRoundedOutline(868, 347, 348, 32, 16, isMocha ? 2 : 1,
                              isMocha ? wutui::COL_CYAN : wutui::COL_BORDER);
        ui.DrawTextCentered(868, 347, 348, 32, modeLabel, wutui::COL_TEXT, wutui::FontId::Small);
    } else {
        ui.DrawTextCentered(678, 350, 538, 28,
                            wutlang::Tr("Instalacion directa desde SD (proteccion anti-brick activa)",
                                        "Direct install from SD (anti-brick protection active)"),
                            wutui::COL_CYAN_SUB, wutui::FontId::Small);
    }

    // Boton principal Instalar / Cancelar (y=392..450)
    bool canInstall = (!st.installing && st.ActiveSourceConnected() && pkgCount > 0);
    uint32_t btnCol = st.cancelling ? wutui::COL_RED_DARK
                    : (st.installing ? wutui::COL_RED
                                     : (canInstall ? wutui::COL_CYAN : wutui::COL_BTN_OFF));
    std::string btnLabel;
    if (st.cancelling) {
        btnLabel = wutlang::Tr("Cancelando...", "Cancelling...");
    } else if (st.installing) {
        btnLabel = wutlang::Tr("Cancelar instalacion [B]", "Cancel install [B]");
    } else if (markedCount > 1) {
        btnLabel = std::string(wutlang::Tr("Instalar ", "Install ")) + std::to_string(markedCount) +
                   wutlang::Tr(" juegos [A]", " games [A]");
    } else {
        btnLabel = wutlang::Tr("Instalar juego [A]", "Install game [A]");
    }
    ui.FillRoundedRect(678, 392, 538, 58, 16, btnCol);
    ui.DrawTextCentered(678, 392, 538, 58, btnLabel,
                        (canInstall || st.installing) ? wutui::COL_WHITE : wutui::COL_MUTED,
                        wutui::FontId::Title);

    // Tarjeta espaciosa de estado y progreso (x=678, y=464, w=538, h=168)
    ui.FillRoundedRect(678, 464, 538, 168, 14, wutui::COL_BOX_SOFT);
    ui.DrawRoundedOutline(678, 464, 538, 168, 14, 1, wutui::COL_BORDER);

    uint32_t stCol = st.statusIsError ? wutui::COL_RED
                   : (st.statusIsSuccess ? wutui::COL_GREEN_HI : wutui::COL_TEXT);
    ui.DrawText(696, 476, st.statusLine, stCol, wutui::FontId::Body, 502);
    if (!st.subStatusLine.empty()) {
        uint32_t subCol = st.statusIsSuccess ? wutui::COL_CYAN_DK : wutui::COL_MUTED;
        ui.DrawText(696, 504, st.subStatusLine, subCol, wutui::FontId::Small, 502);
    }

    ui.FillRoundedRect(696, 536, 502, 18, 9, wutui::COL_TRACK);
    float clamped = std::clamp(st.progress, 0.0f, 1.0f);
    int fillW = static_cast<int>(502.0f * clamped);
    if (fillW > 0) {
        uint32_t barCol = st.statusIsError ? wutui::COL_RED
                        : (st.statusIsSuccess ? wutui::COL_GREEN_HI : wutui::COL_CYAN);
        ui.FillRoundedRect(696, 536, fillW, 18, 9, barCol);
    }

    if (st.installing) {
        char sp[96];
        if (st.speedMBs > 0.01) {
            if (st.queueTotal > 1) {
                std::snprintf(sp, sizeof(sp),
                              wutlang::Tr("Velocidad: %.2f MB/s (%d%%)  |  Juego %d de %d",
                                          "Speed: %.2f MB/s (%d%%)  |  Game %d of %d"),
                              st.speedMBs, static_cast<int>(clamped * 100.0f),
                              st.queueCurrent, st.queueTotal);
            } else {
                std::snprintf(sp, sizeof(sp),
                              wutlang::Tr("Velocidad: %.2f MB/s (%d%%)", "Speed: %.2f MB/s (%d%%)"),
                              st.speedMBs, static_cast<int>(clamped * 100.0f));
            }
        } else if (st.queueTotal > 1) {
            std::snprintf(sp, sizeof(sp),
                          wutlang::Tr("Progreso: %d%%  |  Juego %d de %d", "Progress: %d%%  |  Game %d of %d"),
                          static_cast<int>(clamped * 100.0f), st.queueCurrent, st.queueTotal);
        } else {
            std::snprintf(sp, sizeof(sp), wutlang::Tr("Progreso: %d%%", "Progress: %d%%"),
                          static_cast<int>(clamped * 100.0f));
        }
        ui.DrawTextCentered(696, 574, 502, 32, sp, wutui::COL_CYAN_DK, wutui::FontId::Body);
    } else if (fromNet) {
        // Boton tactil IP Manual [X] (x=696..1198, y=566..616)
        ui.FillRoundedRect(696, 566, 502, 50, 10, wutui::COL_CYAN_LT);
        ui.DrawRoundedOutline(696, 566, 502, 50, 10, 2, wutui::COL_CYAN);
        ui.DrawTextCentered(696, 566, 502, 50,
                            wutlang::Tr("Ingresar IP Manual [X] (si tu router bloquea auto)",
                                        "Enter Manual IP [X] (if router blocks auto)"),
                            wutui::COL_WHITE, wutui::FontId::Small);
    } else if (fromUsb && st.usbFatConnected) {
        ui.FillRoundedRect(696, 566, 502, 50, 10, wutui::COL_CARD_ALT);
        ui.DrawRoundedOutline(696, 566, 502, 50, 10, 1, wutui::COL_CYAN_DK);
        ui.DrawTextCentered(696, 566, 502, 50,
                            wutlang::Tr("Aviso: Retira la memoria USB antes de salir al Menu",
                                        "Notice: Unplug the USB Drive before exiting to Menu"),
                            wutui::COL_CYAN_SUB, wutui::FontId::Small);
    } else if (fromMtp && st.mtpConnected) {
        ui.FillRoundedRect(696, 566, 502, 50, 10, wutui::COL_CARD_ALT);
        ui.DrawRoundedOutline(696, 566, 502, 50, 10, 1, wutui::COL_CYAN_DK);
        ui.DrawTextCentered(696, 566, 502, 50,
                            wutlang::Tr("Android conectado por USB: deteccion automatica activa",
                                        "Android connected via USB: hot-plug detection active"),
                            wutui::COL_CYAN_SUB, wutui::FontId::Small);
    } else {
        ui.DrawTextCentered(696, 574, 502, 32,
                            wutlang::Tr("Proteccion activa: solo juegos, homebrew, updates y DLC",
                                        "Safety active: games, homebrew, updates & DLC only"),
                            wutui::COL_MUTED, wutui::FontId::Small);
    }

    // 4. Footer controles simples (y=668..720)
    const char* footerText = st.installing
        ? wutlang::Tr("[B] o tocar 'Cancelar' para detener   |   [HOME] Menu Wii U",
                      "[B] or tap 'Cancel' to stop   |   [HOME] Wii U Menu")
        : (fromNet
            ? wutlang::Tr("[Arr/Abj] Elegir  [-/ZL] Marcar  [A] Instalar  [Y] Buscar  [X] IP Manual  [B] Cambiar Modo  [+] Salir",
                          "[Up/Dn] Select  [-/ZL] Mark  [A] Install  [Y] Scan  [X] Manual IP  [B] Change Mode  [+] Exit")
            : wutlang::Tr("[Arr/Abj] Elegir  [-/ZL] Marcar  [A] Instalar  [Y] Actualizar  [B] Cambiar Modo  [L-Stick] Idioma  [+] Salir",
                          "[Up/Dn] Select  [-/ZL] Mark  [A] Install  [Y] Refresh  [B] Change Mode  [L-Stick] Lang  [+] Exit"));
    ui.FillRect(0, 668, wutui::LOGICAL_W, 52, wutui::COL_FOOTER);
    ui.DrawTextCentered(0, 668, wutui::LOGICAL_W, 52, footerText, wutui::COL_MUTED, wutui::FontId::Small);

    ui.Present();
}

void PresentDoubleBuffered(wutui::UiCanvas& ui, const AppState& st) {
    DrawUI(ui, st);
    DrawUI(ui, st);
}

bool PollCancelAndRender(wutui::UiCanvas& ui,
                         AppState& st,
                         InputManager& input,
                         OSTime& lastDrawTicks) {
    if (!WHBProcIsRunning()) {
        st.cancelling = true;
        return false;
    }

    InputSnapshot in = input.Poll(ui.HasForeground());
    if (in.triggered & ACT_MUTE) {
        if (gAudioMgr) gAudioMgr->ToggleMuted();
    }
    bool wantCancel = (((in.triggered | in.anyHeld) & ACT_B) != 0) || in.cancelTouchHit;
    if (wantCancel) {
        if (!st.cancelling) {
            st.cancelling = true;
            st.statusLine = wutlang::Tr("Cancelando...", "Cancelling...");
            st.subStatusLine = wutlang::Tr("Deteniendo instalacion...", "Stopping installation...");
            st.speedMBs = 0.0;
            PresentDoubleBuffered(ui, st);
            lastDrawTicks = OSGetSystemTime();
        }
        return false;
    }

    if (ui.ConsumeResumedFlag()) {
        input.Flush();
        PresentDoubleBuffered(ui, st);
        lastDrawTicks = OSGetSystemTime();
    } else if (ui.HasForeground()) {
        OSTime now = OSGetSystemTime();
        if (OSTicksToMilliseconds(now - lastDrawTicks) >= UI_REFRESH_MS) {
            DrawUI(ui, st);
            lastDrawTicks = now;
        }
    }
    if (gAudioMgr) {
        gAudioMgr->Update(ui.HasForeground());
    }
    return true;
}

struct McpAsyncData {
    std::atomic<bool> processing{true};
    std::atomic<int32_t> err{0};
};

static void McpInstallCallback(MCPError err, void* rawData) {
    auto* data = static_cast<McpAsyncData*>(rawData);
    if (!data) return;
    int32_t expected = 0;
    data->err.compare_exchange_strong(expected, static_cast<int32_t>(err));
    data->processing.store(false);
}

bool RunMcpInstallPhase(wutui::UiCanvas& ui,
                        AppState& st,
                        InputManager& input,
                        const std::string& mcpSourceDir,
                        const std::string& fsVerifyDir,
                        bool verifyViaFsa,
                        float baseProg,
                        float progSpan,
                        OSTime& lastDrawTicks,
                        bool& outCancelled) {
    outCancelled = false;

    // Verificacion de seguridad obligatoria antes de llamar a MCP:
    // bloquea cualquier titulo del sistema o ticket del sistema (solo juegos/homebrew/3DS ports/updates/DLC)
    uint64_t tid = 0;
    std::string secErr;
    if (!ValidateTmdFileSafety(fsVerifyDir, verifyViaFsa, st.fsaHandle, tid, secErr)) {
        st.statusIsError = true;
        st.statusIsSuccess = false;
        st.statusLine = secErr;
        st.subStatusLine = wutlang::Tr("Solo se permiten juegos, homebrew, updates y DLC.",
                                       "Only games, homebrew, updates & DLC are allowed.");
        PresentDoubleBuffered(ui, st);
        return false;
    }

    st.statusLine = st.targetUsb
        ? wutlang::Tr("Instalando en Disco USB...", "Installing to USB Storage...")
        : wutlang::Tr("Instalando en Memoria Consola...", "Installing to Console NAND...");
    st.subStatusLine = wutlang::Tr("Registrando juego en la consola...", "Registering game on console...");
    st.speedMBs = 0.0;
    st.progress = baseProg;
    PresentDoubleBuffered(ui, st);
    lastDrawTicks = OSGetSystemTime();

    int32_t mcp = MCP_Open();
    if (mcp < 0) {
        st.statusLine = wutlang::Tr("No se pudo iniciar el instalador del sistema.",
                                    "Could not start system installer.");
        return false;
    }

    MCP_InstallSetTargetDevice(mcp, st.targetUsb ? MCP_INSTALL_TARGET_USB : MCP_INSTALL_TARGET_MLC);
    if (st.targetUsb) {
        int usbIdx = (st.usbMountRoot == "/vol/storage_usb02") ? 2 : 1;
        MCP_InstallSetTargetUsb(mcp, usbIdx);
    } else {
        MCP_InstallSetTargetUsb(mcp, 0);
    }

    auto* infoBuf = static_cast<MCPInstallTitleInfo*>(MEMAllocFromDefaultHeapEx(sizeof(MCPInstallTitleInfo), 0x40));
    auto* progBuf = static_cast<MCPInstallProgress*>(MEMAllocFromDefaultHeapEx(sizeof(MCPInstallProgress), 0x40));
    if (!infoBuf || !progBuf) {
        if (infoBuf) MEMFreeToDefaultHeap(infoBuf);
        if (progBuf) MEMFreeToDefaultHeap(progBuf);
        MCP_Close(mcp);
        st.statusIsError = true;
        st.statusLine = wutlang::Tr("Memoria insuficiente para instalar.", "Not enough memory to install.");
        return false;
    }
    std::memset(infoBuf, 0, sizeof(MCPInstallTitleInfo));
    std::memset(progBuf, 0, sizeof(MCPInstallProgress));

    bool ok = true;
    // 1. Validacion sincrona previa en MCP (usa la misma estructura infoBuf alineada a 0x40)
    MCPError preErr = MCP_InstallGetInfo(mcp, mcpSourceDir.c_str(), reinterpret_cast<MCPInstallInfo*>(infoBuf));
    if (preErr < 0) {
        ok = false;
        st.statusIsError = true;
        char ebuf[96];
        std::snprintf(ebuf, sizeof(ebuf),
                      wutlang::Tr("Paquete WUP invalido o incompleto (0x%08X)",
                                  "Invalid or incomplete WUP package (0x%08X)"),
                      static_cast<unsigned int>(preErr));
        st.statusLine = ebuf;
        st.subStatusLine = wutlang::Tr("Verifica title.tmd, title.tik y que no haya subcarpetas dobles.",
                                       "Check title.tmd, title.tik and avoid nested subfolders.");
    }

    McpAsyncData mcpData{};
    if (ok) {
        // 2. Registrar callback real de IOSU/coreinit en los primeros 8 bytes de MCPInstallTitleInfo (igual que NUSspli)
        mcpData.processing.store(true);
        mcpData.err.store(0);
        auto* cbPtr = reinterpret_cast<uint32_t*>(infoBuf);
        cbPtr[0] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&McpInstallCallback));
        cbPtr[1] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&mcpData));
        DCFlushRange(infoBuf, sizeof(MCPInstallTitleInfo));

        MCPError mErr = MCP_InstallTitleAsync(mcp, mcpSourceDir.c_str(), infoBuf);
        if (mErr < 0) {
            mcpData.processing.store(false);
            ok = false;
            st.statusIsError = true;
            char ebuf[96];
            std::snprintf(ebuf, sizeof(ebuf),
                          wutlang::Tr("Error al iniciar instalacion (0x%08X)",
                                      "Failed to start install (0x%08X)"),
                          static_cast<unsigned int>(mErr));
            st.statusLine = ebuf;
        } else {
            bool abortSent = false;
            OSTime abortTicks = 0;

            while (mcpData.processing.load()) {
                if (!abortSent && !PollCancelAndRender(ui, st, input, lastDrawTicks)) {
                    MCP_InstallTitleAbort(mcp);
                    outCancelled = true;
                    ok = false;
                    abortSent = true;
                    abortTicks = OSGetSystemTime();
                }
                if (abortSent) {
                    if (OSTicksToMilliseconds(OSGetSystemTime() - abortTicks) >= 4000) {
                        break;
                    }
                    OSSleepTicks(OSMillisecondsToTicks(30));
                    continue;
                }

                MCPError pErr = MCP_InstallGetProgress(mcp, progBuf);
                if (pErr == 0 && progBuf->inProgress != 0 && progBuf->sizeTotal > 0) {
                    float mcpRatio = static_cast<float>(progBuf->sizeProgress) /
                                     static_cast<float>(progBuf->sizeTotal);
                    if (mcpRatio > 1.0f) mcpRatio = 1.0f;
                    st.progress = baseProg + progSpan * mcpRatio;
                }
                OSSleepTicks(OSMillisecondsToTicks(30));
            }

            // 3. Evaluar el codigo de resultado REAL devuelto por el callback de IOSU MCP
            if (ok && !outCancelled) {
                int32_t finalErr = mcpData.err.load();
                if (finalErr != 0) {
                    ok = false;
                    st.statusIsError = true;
                    uint32_t uErr = static_cast<uint32_t>(finalErr);
                    char ebuf[112];
                    if (uErr == 0xFFFBF442u || uErr == 0xFFFBF441u || uErr == 0xFFFBF43Fu) {
                        std::snprintf(ebuf, sizeof(ebuf),
                                      wutlang::Tr("Faltan sigpatches o ticket invalido (0x%08X)",
                                                  "Missing sigpatches or invalid ticket (0x%08X)"),
                                      uErr);
                        st.subStatusLine = wutlang::Tr("Copia 01_sigpatches.rpx en aroma/modules/setup/",
                                                       "Copy 01_sigpatches.rpx to aroma/modules/setup/");
                    } else if (uErr == 0xFFFBF440u) {
                        std::snprintf(ebuf, sizeof(ebuf),
                                      wutlang::Tr("Archivo .app/.h3 corrupto (0x%08X)",
                                                  "Corrupt .app/.h3 file (0x%08X)"),
                                      uErr);
                        st.subStatusLine = wutlang::Tr("Vuelve a descargar o copiar el juego.",
                                                       "Re-download or copy the game again.");
                    } else if (uErr == 0xFFFBFFE4u) {
                        std::snprintf(ebuf, sizeof(ebuf),
                                      wutlang::Tr("Espacio insuficiente en destino (0x%08X)",
                                                  "Not enough space on target (0x%08X)"),
                                      uErr);
                        st.subStatusLine = wutlang::Tr("Libera espacio en Disco USB o Memoria Consola.",
                                                       "Free up space on USB Storage or Console NAND.");
                    } else if (uErr == 0xFFFBF3E2u) {
                        std::snprintf(ebuf, sizeof(ebuf),
                                      wutlang::Tr("Faltan archivos en el paquete WUP (0x%08X)",
                                                  "Missing files in WUP package (0x%08X)"),
                                      uErr);
                        st.subStatusLine = wutlang::Tr("Verifica que el juego este completo.",
                                                       "Check that the game package is complete.");
                    } else {
                        std::snprintf(ebuf, sizeof(ebuf),
                                      wutlang::Tr("Error de instalacion MCP (0x%08X)",
                                                  "MCP install error (0x%08X)"),
                                      uErr);
                        if (tid != 0) {
                            char tbuf[48];
                            std::snprintf(tbuf, sizeof(tbuf), "TID: %016llX", static_cast<unsigned long long>(tid));
                            st.subStatusLine = tbuf;
                        }
                    }
                    st.statusLine = ebuf;
                }
            }
        }
    }

    MEMFreeToDefaultHeap(infoBuf);
    MEMFreeToDefaultHeap(progBuf);
    MCP_Close(mcp);
    return ok;
}

struct InstallSessionGuard {
    AppState& st;
    InputManager& input;
    InstallSessionGuard(AppState& s, InputManager& in) : st(s), input(in) {
        st.cancelling = false;
        st.installing = true;
        input.BeginInstallGuard();
    }
    ~InstallSessionGuard() {
        st.cancelling = false;
        st.installing = false;
        st.queueCurrent = 0;
        st.queueTotal = 0;
        input.EndInstallGuard();
    }
};

bool RunSinglePackageInstall(wutui::UiCanvas& ui,
                             AppState& st,
                             InputManager& input,
                             int pkgIdx,
                             bool& outCancelled) {
    outCancelled = false;
    bool fromSd  = (st.source == PkgSource::SdCard);
    bool fromUsb = (st.source == PkgSource::UsbFat);
    bool fromMtp = (st.source == PkgSource::AndroidMtp);
    bool useFsa  = (st.mode == TransferMode::NetFsaMocha);

    if (pkgIdx < 0 || pkgIdx >= st.ActivePkgCount()) return false;

    // Modo SD directo (como WUP Installer GX2): instala directo desde SD:/install/ via MCP
    if (fromSd) {
        const SdPkg sdPkg = st.sdPkgs[pkgIdx];
        st.progress = 0.0f;
        st.speedMBs = 0.0;
        st.statusIsError = false;
        st.statusIsSuccess = false;
        st.statusLine = wutlang::Tr("Verificando paquete en Tarjeta SD...", "Verifying SD Card package...");
        st.subStatusLine = sdPkg.name;
        PresentDoubleBuffered(ui, st);

        UpdateAllFreeSpace(st);
        if (st.mochaUnlocked && sdPkg.totalBytes > 0) {
            if (st.targetUsb) {
                if (!st.usbAvailable) {
                    st.statusIsError = true;
                    st.statusLine = wutlang::Tr("Disco USB de Wii U no conectado.", "Wii U USB Storage not connected.");
                    return false;
                }
                if (st.usbFreeBytes < sdPkg.totalBytes + (64ULL * 1024 * 1024)) {
                    st.statusIsError = true;
                    st.statusLine = wutlang::Tr("Espacio insuficiente en Disco USB.", "Not enough space on USB Storage.");
                    st.subStatusLine = std::string(wutlang::Tr("Necesita ", "Needs ")) + wutui::UiCanvas::FormatBytes(sdPkg.totalBytes);
                    return false;
                }
            } else if (st.nandFreeBytes < sdPkg.totalBytes + (128ULL * 1024 * 1024)) {
                st.statusIsError = true;
                st.statusLine = wutlang::Tr("Espacio insuficiente en Memoria Consola.", "Not enough space on Console NAND.");
                st.subStatusLine = std::string(wutlang::Tr("Necesita ", "Needs ")) + wutui::UiCanvas::FormatBytes(sdPkg.totalBytes);
                return false;
            }
        }

        OSTime lastDrawTicks = OSGetSystemTime();
        bool ok = RunMcpInstallPhase(ui, st, input, sdPkg.mcpPath, sdPkg.fsPath, false,
                                     0.0f, 1.0f, lastDrawTicks, outCancelled);
        UpdateAllFreeSpace(st);
        return ok;
    }

    std::string pkgName;
    uint64_t pkgTotalBytes = 0;
    usbfat::UsbPkg usbPkgCopy;
    usbaoa::AoaPkg mtpPkgCopy;
    if (fromUsb) {
        usbPkgCopy = st.usbPkgs[pkgIdx];
        pkgName = usbPkgCopy.name;
        pkgTotalBytes = usbPkgCopy.totalBytes;
    } else if (fromMtp) {
        mtpPkgCopy = st.mtpPkgs[pkgIdx];
        pkgName = mtpPkgCopy.name;
        pkgTotalBytes = mtpPkgCopy.totalBytes;
    } else {
        pkgName = st.pkgs[pkgIdx].name;
        pkgTotalBytes = st.pkgs[pkgIdx].totalBytes;
    }

    st.progress = 0.0f;
    st.speedMBs = 0.0;
    st.statusIsError = false;
    st.statusIsSuccess = false;
    st.statusLine = fromMtp
        ? wutlang::Tr("Preparando copia desde Android...", "Preparing copy from Android...")
        : (fromUsb
            ? wutlang::Tr("Preparando copia desde Memoria USB...", "Preparing copy from USB Drive...")
            : wutlang::Tr("Preparando descarga por Red...", "Preparing Network download..."));
    st.subStatusLine = pkgName;
    PresentDoubleBuffered(ui, st);

    OSTime lastDrawTicks = OSGetSystemTime();
    NetCancelCtx cancelCtx{&ui, &st, &input, &lastDrawTicks, false};

    UpdateAllFreeSpace(st);
    std::string stageFsDir;
    std::string stageMcpDir;

    if (useFsa) {
        if (!st.mochaUnlocked || st.fsaHandle < 0) {
            st.statusIsError = true;
            st.statusLine = wutlang::Tr("Modo directo no disponible.", "Direct mode unavailable.");
            st.subStatusLine = wutlang::Tr("Cambia el metodo de copia con [L / R].", "Change copy method with [L / R].");
            return false;
        }
        const uint64_t padUsb  = 64ULL * 1024 * 1024;
        const uint64_t padNand = 128ULL * 1024 * 1024;
        std::string stagingBase;

        if (st.targetUsb) {
            if (!st.usbAvailable) {
                st.statusIsError = true;
                st.statusLine = wutlang::Tr("Disco USB de Wii U no conectado.", "Wii U USB Storage not connected.");
                return false;
            }
            if (st.usbFreeBytes >= pkgTotalBytes * 2 + padUsb) {
                stagingBase = st.usbMountRoot + "/usr/tmp/wiiu_transfer";
            } else if (st.nandFreeBytes >= pkgTotalBytes + padNand) {
                stagingBase = "/vol/storage_mlc01/usr/tmp/wiiu_transfer";
            } else {
                st.statusIsError = true;
                st.statusLine = wutlang::Tr("Espacio insuficiente para copia directa.", "Not enough space for direct copy.");
                st.subStatusLine = wutlang::Tr("Cambia a 'Usando tarjeta SD temporal' con [L/R].",
                                               "Switch to 'Using temporary SD card' with [L/R].");
                return false;
            }
        } else {
            if (st.usbAvailable && st.usbFreeBytes >= pkgTotalBytes + padUsb) {
                stagingBase = st.usbMountRoot + "/usr/tmp/wiiu_transfer";
            } else if (st.nandFreeBytes >= pkgTotalBytes * 2 + padNand) {
                stagingBase = "/vol/storage_mlc01/usr/tmp/wiiu_transfer";
            } else {
                st.statusIsError = true;
                st.statusLine = wutlang::Tr("Espacio insuficiente en la consola.", "Not enough space on console.");
                st.subStatusLine = wutlang::Tr("Cambia a 'Usando tarjeta SD temporal' con [L/R].",
                                               "Switch to 'Using temporary SD card' with [L/R].");
                return false;
            }
        }
        stageFsDir = stagingBase + "/pkg";
        stageMcpDir = stageFsDir;
    } else {
        if (!st.sdMounted) {
            st.statusIsError = true;
            st.statusLine = wutlang::Tr("Error: Tarjeta SD no detectada.", "Error: SD Card not detected.");
            return false;
        }
        if (pkgTotalBytes > 0 && st.sdFreeBytes < pkgTotalBytes + (16ULL * 1024 * 1024)) {
            st.statusIsError = true;
            st.statusLine = wutlang::Tr("Espacio insuficiente en la Tarjeta SD.", "Not enough space on SD Card.");
            st.subStatusLine = std::string(wutlang::Tr("Necesita ", "Needs ")) + wutui::UiCanvas::FormatBytes(pkgTotalBytes);
            return false;
        }
        // Verificar tambien espacio libre en el destino final (Disco USB o Memoria Consola)
        // antes de perder tiempo copiando un juego grande (hasta ~25 GB) a la SD temporal
        if (st.mochaUnlocked && pkgTotalBytes > 0) {
            if (st.targetUsb) {
                if (!st.usbAvailable) {
                    st.statusIsError = true;
                    st.statusLine = wutlang::Tr("Disco USB de Wii U no conectado.", "Wii U USB Storage not connected.");
                    return false;
                }
                if (st.usbFreeBytes < pkgTotalBytes + (64ULL * 1024 * 1024)) {
                    st.statusIsError = true;
                    st.statusLine = wutlang::Tr("Espacio insuficiente en Disco USB.", "Not enough space on USB Storage.");
                    st.subStatusLine = std::string(wutlang::Tr("Necesita ", "Needs ")) + wutui::UiCanvas::FormatBytes(pkgTotalBytes);
                    return false;
                }
            } else if (st.nandFreeBytes < pkgTotalBytes + (128ULL * 1024 * 1024)) {
                st.statusIsError = true;
                st.statusLine = wutlang::Tr("Espacio insuficiente en Memoria Consola.", "Not enough space on Console NAND.");
                st.subStatusLine = std::string(wutlang::Tr("Necesita ", "Needs ")) + wutui::UiCanvas::FormatBytes(pkgTotalBytes);
                return false;
            }
        }
        stageFsDir  = std::string(SD_TMP_BASE_FS) + "/pkg";
        stageMcpDir = std::string(SD_TMP_BASE_MCP) + "/pkg";
    }

    if (!PollCancelAndRender(ui, st, input, lastDrawTicks)) {
        outCancelled = true;
        return false;
    }

    int sock = -1;
    std::vector<RemoteFile> remoteFiles;
    if (!fromUsb && !fromMtp) {
        sock = ConnectTcp(st.serverIp, st.serverPort, 3000, &cancelCtx);
        if (sock < 0) {
            if (cancelCtx.cancelled) {
                outCancelled = true;
            } else {
                st.statusIsError = true;
                st.statusLine = "No se pudo conectar por Red.";
            }
            return false;
        }

        st.statusLine = "Preparando archivos del juego...";
        PresentDoubleBuffered(ui, st);
        lastDrawTicks = OSGetSystemTime();

        if (!CollectRemoteFilesRecursive(sock, pkgName, "", remoteFiles, &cancelCtx) || remoteFiles.empty()) {
            shutdown(sock, SHUT_RDWR);
            close(sock);
            if (cancelCtx.cancelled) {
                outCancelled = true;
            } else {
                st.statusIsError = true;
                st.statusLine = "Carpeta del juego vacia o error de lectura.";
            }
            return false;
        }
    } else if (fromUsb) {
        if (!st.usbFat.IsMounted() || usbPkgCopy.files.empty()) {
            st.statusIsError = true;
            st.statusLine = "Memoria USB desconectada o sin archivos.";
            st.subStatusLine = "Pulsa [Y] para volver a buscar.";
            return false;
        }
    } else {
        if (!st.mtpDev.IsConnected() || mtpPkgCopy.files.empty()) {
            st.statusIsError = true;
            st.statusLine = "Android desconectado o sin archivos.";
            st.subStatusLine = "Pulsa [Y] para volver a buscar.";
            return false;
        }
    }

    // Asignar quad-buffer de 2 MB (8 MB en total) alineado a 0x40 + stack de hilo escritor en CPU2
    uint8_t* streamBufs[STREAM_BUF_COUNT]{nullptr, nullptr, nullptr, nullptr};
    auto* stdioVbuf = !useFsa ? static_cast<char*>(MEMAllocFromDefaultHeapEx(STDIO_BUF_SIZE, 0x40)) : nullptr;
    auto* stack = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(WRITER_STACK_SIZE, 0x20));
    auto* wThread = static_cast<OSThread*>(MEMAllocFromDefaultHeapEx(sizeof(OSThread), 0x20));

    bool allocOk = (stack != nullptr) && (wThread != nullptr);
    for (uint32_t bi = 0; bi < STREAM_BUF_COUNT; ++bi) {
        streamBufs[bi] = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(STREAM_BUF_SIZE, 0x40));
        if (!streamBufs[bi]) allocOk = false;
    }

    if (!allocOk) {
        for (uint32_t bi = 0; bi < STREAM_BUF_COUNT; ++bi) {
            if (streamBufs[bi]) MEMFreeToDefaultHeap(streamBufs[bi]);
        }
        if (stdioVbuf) MEMFreeToDefaultHeap(stdioVbuf);
        if (stack) MEMFreeToDefaultHeap(stack);
        if (wThread) MEMFreeToDefaultHeap(wThread);
        if (sock >= 0) close(sock);
        st.statusIsError = true;
        st.statusLine = "Memoria insuficiente para iniciar la copia.";
        return false;
    }

    if (useFsa) {
        FsaRemoveDirRecursive(st.fsaHandle, stageFsDir);
        FsaEnsureDirRecursive(st.fsaHandle, stageFsDir);
    } else {
        RemoveDirRecursive(stageFsDir);
        EnsureDirRecursive(stageFsDir);
    }

    WriterContext wctx{};
    wctx.useFsa = useFsa;
    wctx.fsaHandle = st.fsaHandle;
    for (uint32_t bi = 0; bi < STREAM_BUF_COUNT; ++bi) {
        wctx.bufs[bi] = streamBufs[bi];
    }
    OSInitMessageQueue(&wctx.freeQ, wctx.freeMsgs, STREAM_BUF_COUNT);
    OSInitMessageQueue(&wctx.writeQ, wctx.writeMsgs, 16);
    OSInitMessageQueue(&wctx.ackQ, wctx.ackMsgs, 4);

    for (uintptr_t i = 0; i < STREAM_BUF_COUNT; ++i) {
        OSMessage m{};
        m.message = reinterpret_cast<void*>(i);
        OSSendMessage(&wctx.freeQ, &m, OS_MESSAGE_FLAGS_BLOCKING);
    }

    OSCreateThread(wThread, WriterThreadEntry, 0, &wctx,
                   stack + WRITER_STACK_SIZE, WRITER_STACK_SIZE,
                   16, OS_THREAD_ATTRIB_AFFINITY_CPU2);
    OSResumeThread(wThread);

    uint64_t totalBytes = 0;
    size_t fileCount = fromMtp ? mtpPkgCopy.files.size()
                               : (fromUsb ? usbPkgCopy.files.size() : remoteFiles.size());
    if (fromMtp) {
        for (const auto& f : mtpPkgCopy.files) totalBytes += f.size;
    } else if (fromUsb) {
        for (const auto& f : usbPkgCopy.files) totalBytes += f.size;
    } else {
        for (const auto& f : remoteFiles) totalBytes += f.size;
    }

    uint64_t totalDownloaded = 0;
    bool ok = true;
    OSTime startTicks = OSGetSystemTime();
    lastDrawTicks = startTicks;
    std::string lastCreatedDir;

    for (size_t fi = 0; fi < fileCount && ok; ++fi) {
        if (!PollCancelAndRender(ui, st, input, lastDrawTicks)) {
            outCancelled = true;
            ok = false;
            wctx.cancelRequested = true;
            break;
        }

        const std::string& subPath = fromMtp ? mtpPkgCopy.files[fi].subPath
                                             : (fromUsb ? usbPkgCopy.files[fi].subPath : remoteFiles[fi].subPath);
        uint64_t fileSize = fromMtp ? mtpPkgCopy.files[fi].size
                                    : (fromUsb ? usbPkgCopy.files[fi].size : remoteFiles[fi].size);

        std::string localPath = stageFsDir + "/" + subPath;
        size_t slashPos = localPath.find_last_of('/');
        if (slashPos != std::string::npos) {
            std::string parentDir = localPath.substr(0, slashPos);
            if (parentDir != lastCreatedDir) {
                if (useFsa) FsaEnsureDirRecursive(st.fsaHandle, parentDir);
                else EnsureDirRecursive(parentDir);
                lastCreatedDir = std::move(parentDir);
            }
        }

        if (useFsa) {
            wctx.fsaFile = 0;
            FSError fErr = static_cast<FSError>(-1);
            // Evitar preasignacion en archivos .app enormes (>64 MB) porque bloquea IOS-FS varios segundos
            if (fileSize > 0 && fileSize <= 64ULL * 1024 * 1024) {
                fErr = FSAOpenFileEx(st.fsaHandle, localPath.c_str(), "wb",
                                     static_cast<FSMode>(0x666), FS_OPEN_FLAG_PREALLOC_SIZE,
                                     static_cast<uint32_t>(fileSize), &wctx.fsaFile);
            }
            if (fErr < 0) {
                fErr = FSAOpenFileEx(st.fsaHandle, localPath.c_str(), "wb",
                                     static_cast<FSMode>(0x666), FS_OPEN_FLAG_NONE, 0, &wctx.fsaFile);
            }
            if (fErr < 0) {
                ok = false;
                char ebuf[64];
                std::snprintf(ebuf, sizeof(ebuf), "Error preparando archivo (%d)", fErr);
                st.statusLine = ebuf;
                st.subStatusLine = subPath;
                break;
            }
        } else {
            wctx.stdioFile = std::fopen(localPath.c_str(), "wb");
            if (!wctx.stdioFile) {
                ok = false;
                st.statusLine = "Error creando archivo en la Tarjeta SD.";
                st.subStatusLine = subPath;
                break;
            }
            if (stdioVbuf) {
                std::setvbuf(wctx.stdioFile, stdioVbuf, _IOFBF, STDIO_BUF_SIZE);
            }
        }

        const char* prefix = fromMtp
            ? wutlang::Tr("Copiando de Android (", "Copying from Android (")
            : (fromUsb
                ? wutlang::Tr("Copiando de Memoria USB (", "Copying from USB Drive (")
                : wutlang::Tr("Recibiendo por Red (", "Receiving via Network ("));
        st.statusLine = std::string(prefix) +
                        std::to_string(fi + 1) + "/" + std::to_string(fileCount) + ") " + pkgName;
        st.subStatusLine = subPath;

        uint64_t streamSize = 0;
        usbfat::UsbFatVolume::FileStream usbStream;
        usbaoa::UsbAoaDevice::FileStream mtpStream;
        if (fromMtp) {
            streamSize = fileSize;
            if (!mtpStream.Open(&st.mtpDev, mtpPkgCopy.files[fi].fileId, fileSize)) {
                ok = false;
                wctx.cancelRequested = true;
                st.statusLine = "Error abriendo archivo en Android.";
                if (!st.mtpDev.LastError().empty()) {
                    st.subStatusLine = st.mtpDev.LastError();
                }
                if (useFsa) FSACloseFile(st.fsaHandle, wctx.fsaFile);
                else std::fclose(wctx.stdioFile);
                break;
            }
        } else if (fromUsb) {
            streamSize = fileSize;
            usbStream.Open(&st.usbFat, usbPkgCopy.files[fi]);
        } else {
            bool streamStarted = false;
            for (int attempt = 0; attempt < 2 && !streamStarted; ++attempt) {
                if (attempt > 0) {
                    if (sock >= 0) {
                        shutdown(sock, SHUT_RDWR);
                        close(sock);
                    }
                    sock = ConnectTcp(st.serverIp, st.serverPort, 4000, &cancelCtx);
                    if (sock < 0) break;
                }
                NetFsaHeader resp{};
                const std::string& relPath = remoteFiles[fi].relPath;
                if (SendCmdAndHeader(sock, NETFSA_CMD_STREAM, relPath.data(),
                                     static_cast<uint32_t>(relPath.size()), resp, &cancelCtx) &&
                    resp.cmdOrStatus == NETFSA_OK && resp.payloadLen == sizeof(uint64_t) &&
                    RecvExact(sock, &streamSize, sizeof(streamSize), 15000, &cancelCtx)) {
                    streamStarted = true;
                } else if (cancelCtx.cancelled) {
                    break;
                }
            }
            if (!streamStarted) {
                ok = false;
                wctx.cancelRequested = true;
                if (cancelCtx.cancelled) {
                    outCancelled = true;
                } else {
                    st.statusLine = "Error iniciando descarga por Red.";
                }
                if (useFsa) FSACloseFile(st.fsaHandle, wctx.fsaFile);
                else std::fclose(wctx.stdioFile);
                break;
            }
        }

        uint64_t remaining = streamSize;
        const uint32_t activeSliceSize = fromUsb ? USB_SLICE_SIZE : NET_SLICE_SIZE;
        while (remaining > 0 && ok) {
            OSMessage freeMsg{};
            while (!OSReceiveMessage(&wctx.freeQ, &freeMsg, OS_MESSAGE_FLAGS_NONE)) {
                if (!PollCancelAndRender(ui, st, input, lastDrawTicks)) {
                    outCancelled = true;
                    ok = false;
                    wctx.cancelRequested = true;
                    break;
                }
                OSSleepTicks(OSMillisecondsToTicks(2));
            }
            if (!ok) break;

            uintptr_t bufIdx = reinterpret_cast<uintptr_t>(freeMsg.message);

            if (wctx.writeError) {
                ok = false;
                char ebuf[64];
                std::snprintf(ebuf, sizeof(ebuf),
                              useFsa ? "Error guardando datos (%d)" : "Error guardando en Tarjeta SD",
                              static_cast<int>(wctx.lastFsaErr));
                st.statusLine = ebuf;
                OSMessage ret{};
                ret.message = reinterpret_cast<void*>(bufIdx);
                OSSendMessage(&wctx.freeQ, &ret, OS_MESSAGE_FLAGS_BLOCKING);
                break;
            }

            uint32_t blockLen = static_cast<uint32_t>(std::min<uint64_t>(STREAM_BUF_SIZE, remaining));
            uint32_t blockReceived = 0;

            while (blockReceived < blockLen) {
                if (!PollCancelAndRender(ui, st, input, lastDrawTicks)) {
                    outCancelled = true;
                    ok = false;
                    wctx.cancelRequested = true;
                    break;
                }
                uint32_t slice = std::min<uint32_t>(activeSliceSize, blockLen - blockReceived);
                if (fromMtp) {
                    if (!mtpStream.ReadExact(wctx.bufs[bufIdx] + blockReceived, slice)) {
                        ok = false;
                        wctx.cancelRequested = true;
                        st.statusLine = "Error leyendo datos de Android.";
                        if (!st.mtpDev.LastError().empty()) {
                            st.subStatusLine = st.mtpDev.LastError();
                        }
                        break;
                    }
                } else if (fromUsb) {
                    if (!usbStream.ReadExact(wctx.bufs[bufIdx] + blockReceived, slice)) {
                        ok = false;
                        wctx.cancelRequested = true;
                        st.statusLine = "Error leyendo Memoria USB.";
                        break;
                    }
                } else {
                    if (!RecvExact(sock, wctx.bufs[bufIdx] + blockReceived, slice, 15000, &cancelCtx)) {
                        ok = false;
                        wctx.cancelRequested = true;
                        if (cancelCtx.cancelled) {
                            outCancelled = true;
                        } else {
                            st.statusLine = "Se perdio la conexion de Red.";
                        }
                        break;
                    }
                }
                blockReceived += slice;
                totalDownloaded += slice;

                uint64_t ms = OSTicksToMilliseconds(OSGetSystemTime() - startTicks);
                if (ms > 0) {
                    st.speedMBs = (static_cast<double>(totalDownloaded) / (1024.0 * 1024.0)) /
                                  (static_cast<double>(ms) / 1000.0);
                }
                if (totalBytes > 0) {
                    st.progress = 0.65f * (static_cast<float>(totalDownloaded) / static_cast<float>(totalBytes));
                }
            }

            if (ok && blockReceived > 0) {
                OSMessage wMsg{};
                wMsg.message = reinterpret_cast<void*>(bufIdx);
                wMsg.args[0] = blockReceived;
                wMsg.args[1] = WCMD_WRITE;
                OSSendMessage(&wctx.writeQ, &wMsg, OS_MESSAGE_FLAGS_BLOCKING);
                remaining -= blockReceived;
            } else {
                OSMessage ret{};
                ret.message = reinterpret_cast<void*>(bufIdx);
                OSSendMessage(&wctx.freeQ, &ret, OS_MESSAGE_FLAGS_BLOCKING);
            }
        }

        if (!ok) {
            wctx.cancelRequested = true;
            if (sock >= 0) {
                shutdown(sock, SHUT_RDWR);
                close(sock);
                sock = -1;
            }
        }

        OSMessage syncMsg{};
        syncMsg.args[1] = WCMD_SYNC;
        OSSendMessage(&wctx.writeQ, &syncMsg, OS_MESSAGE_FLAGS_BLOCKING);
        OSMessage ack{};
        while (!OSReceiveMessage(&wctx.ackQ, &ack, OS_MESSAGE_FLAGS_NONE)) {
            WHBProcIsRunning();
            OSSleepTicks(OSMillisecondsToTicks(2));
        }

        if (wctx.writeError && ok) {
            ok = false;
            st.statusLine = useFsa ? "Error guardando datos en la consola." : "Error guardando en la Tarjeta SD.";
        }

        if (useFsa) FSACloseFile(st.fsaHandle, wctx.fsaFile);
        else std::fclose(wctx.stdioFile);
    }

    if (sock >= 0) {
        if (!ok) shutdown(sock, SHUT_RDWR);
        close(sock);
        sock = -1;
    }
    if (!ok) {
        wctx.cancelRequested = true;
    }
    OSMessage quitMsg{};
    quitMsg.args[1] = WCMD_QUIT;
    OSSendMessage(&wctx.writeQ, &quitMsg, OS_MESSAGE_FLAGS_BLOCKING);
    int threadRes = 0;
    OSJoinThread(wThread, &threadRes);

    MEMFreeToDefaultHeap(wThread);
    MEMFreeToDefaultHeap(stack);
    if (stdioVbuf) MEMFreeToDefaultHeap(stdioVbuf);
    for (uint32_t bi = 0; bi < STREAM_BUF_COUNT; ++bi) {
        if (streamBufs[bi]) MEMFreeToDefaultHeap(streamBufs[bi]);
    }

    if (ok) {
        ok = RunMcpInstallPhase(ui, st, input, stageMcpDir, stageFsDir, useFsa, 0.66f, 0.34f, lastDrawTicks, outCancelled);
    }

    std::string savedErrSub = ok ? "" : st.subStatusLine;
    st.subStatusLine = "Limpiando archivos temporales...";
    PresentDoubleBuffered(ui, st);
    if (useFsa) FsaRemoveDirRecursive(st.fsaHandle, stageFsDir);
    else RemoveDirRecursive(stageFsDir);
    UpdateAllFreeSpace(st);
    if (!ok && !savedErrSub.empty()) {
        st.subStatusLine = savedErrSub;
    }

    return ok;
}

void RunInstallQueue(wutui::UiCanvas& ui, AppState& st, InputManager& input) {
    bool fromUsb = (st.source == PkgSource::UsbFat);
    bool fromMtp = (st.source == PkgSource::AndroidMtp);

    std::vector<int> queue;
    int pkgCount = st.ActivePkgCount();
    for (int i = 0; i < pkgCount; ++i) {
        if (st.IsMarked(i)) queue.push_back(i);
    }
    if (queue.empty() && st.selectedIdx >= 0 && st.selectedIdx < pkgCount) {
        queue.push_back(st.selectedIdx);
    }
    if (queue.empty()) return;

    InstallSessionGuard sessionGuard(st, input);
    st.queueTotal = static_cast<int>(queue.size());
    st.queueCurrent = 0;

    int installedOk = 0;
    int failedCount = 0;
    bool cancelled = false;
    bool hadError = false;
    std::string lastErrLine;
    std::string lastErrSub;

    for (size_t qi = 0; qi < queue.size(); ++qi) {
        int idx = queue[qi];
        st.queueCurrent = static_cast<int>(qi) + 1;
        st.selectedIdx = idx;
        st.ClampSelection();

        bool pkgCancelled = false;
        bool ok = RunSinglePackageInstall(ui, st, input, idx, pkgCancelled);
        if (ok) {
            ++installedOk;
            st.SetMarked(idx, false);
        } else if (pkgCancelled) {
            cancelled = true;
            break;
        } else {
            hadError = true;
            ++failedCount;
            lastErrLine = st.statusLine;
            lastErrSub = st.subStatusLine;
            // Si hay mas juegos en la cola (ej. uno grande no cupo o fallo), continuar con los demas
            if (qi + 1 < queue.size()) {
                continue;
            }
            break;
        }
    }

    st.cancelling = false;
    st.installing = false;
    st.speedMBs = 0.0;
    int totalQ = static_cast<int>(queue.size());
    st.queueCurrent = 0;
    st.queueTotal = 0;

    if (!cancelled && !hadError && installedOk == totalQ) {
        st.progress = 1.0f;
        st.statusIsError = false;
        st.statusIsSuccess = true;
        if (totalQ > 1) {
            st.statusLine = std::string(wutlang::Tr("Se instalaron ", "Installed ")) +
                            std::to_string(installedOk) + wutlang::Tr(" de ", " of ") +
                            std::to_string(totalQ) + wutlang::Tr(" juegos!", " games!");
        } else if (fromMtp) {
            st.statusLine = wutlang::Tr("Juego instalado desde tu Android!", "Game installed from Android!");
        } else if (fromUsb) {
            st.statusLine = wutlang::Tr("Juego instalado desde Memoria USB!", "Game installed from USB Drive!");
        } else {
            st.statusLine = wutlang::Tr("Juego instalado correctamente!", "Game installed successfully!");
        }
        st.subStatusLine = fromUsb
            ? wutlang::Tr("Retira la memoria USB antes de salir al Menu Wii U.",
                          "Unplug the USB Drive before exiting to Wii U Menu.")
            : (st.targetUsb
                ? wutlang::Tr("Guardado en Disco USB.", "Saved to USB Storage.")
                : wutlang::Tr("Guardado en Memoria Consola.", "Saved to Console NAND."));
    } else if (!cancelled && hadError && installedOk > 0 && totalQ > 1) {
        st.progress = 1.0f;
        st.statusIsError = false;
        st.statusIsSuccess = true;
        st.statusLine = std::string(wutlang::Tr("Instalados ", "Installed ")) +
                        std::to_string(installedOk) + wutlang::Tr(" de ", " of ") +
                        std::to_string(totalQ) + " (" + std::to_string(failedCount) +
                        wutlang::Tr(" omitido).", " skipped).");
        st.subStatusLine = !lastErrLine.empty()
            ? lastErrLine
            : wutlang::Tr("Los juegos con error quedaron marcados.", "Failed games remain marked.");
    } else if (!cancelled && hadError && !lastErrLine.empty()) {
        st.statusIsError = true;
        st.statusIsSuccess = false;
        st.statusLine = lastErrLine;
        st.subStatusLine = lastErrSub;
    } else if (cancelled) {
        st.progress = 0.0f;
        st.statusIsError = false;
        st.statusIsSuccess = false;
        if (totalQ > 1) {
            st.statusLine = std::string(wutlang::Tr("Instalacion cancelada (", "Installation cancelled (")) +
                            std::to_string(installedOk) + "/" + std::to_string(totalQ) +
                            wutlang::Tr(" listos).", " done).");
        } else {
            st.statusLine = wutlang::Tr("Instalacion cancelada.", "Installation cancelled.");
        }
        st.subStatusLine = fromUsb
            ? wutlang::Tr("Archivos temporales borrados. Retira la memoria USB al salir.",
                          "Temp files cleaned. Unplug the USB Drive before exiting.")
            : wutlang::Tr("Archivos temporales borrados.", "Temporary files cleaned.");
    } else {
        st.statusIsError = true;
        st.statusIsSuccess = false;
    }
}

void HandleTouch(int x,
                 int y,
                 AppState& st,
                 bool& triggerScan,
                 bool& triggerEnterMode,
                 bool& triggerBackHome,
                 bool& triggerOpenIpKeypad,
                 bool& triggerInstall,
                 bool& dirty) {
    // Header: Boton Musica SI/NO (x=806..938, y<=96)
    if (y <= 96 && x >= 806 && x <= 938) {
        if (gAudioMgr) {
            gAudioMgr->ToggleMuted();
            dirty = true;
        }
        return;
    }
    // Header: Boton Idioma ES/EN (x=942..1044, y<=96)
    if (y <= 96 && x >= 942 && x <= 1044) {
        wutlang::ToggleLanguage();
        dirty = true;
        return;
    }

    if (st.screen == ScreenMode::HomeSelector) {
        // 4 tarjetas de modo (2x2)
        if (y >= 198 && y <= 404) {
            if (x >= 64 && x <= 624) { st.homeIdx = 0; triggerEnterMode = true; dirty = true; return; }
            if (x >= 656 && x <= 1216) { st.homeIdx = 1; triggerEnterMode = true; dirty = true; return; }
        }
        if (y >= 424 && y <= 630) {
            if (x >= 64 && x <= 624) { st.homeIdx = 2; triggerEnterMode = true; dirty = true; return; }
            if (x >= 656 && x <= 1216) { st.homeIdx = 3; triggerEnterMode = true; dirty = true; return; }
        }
        return;
    }

    if (st.screen == ScreenMode::IpKeypad) {
        for (int i = 0; i < 15; ++i) {
            int r = i / 3;
            int c = i % 3;
            int kx = 380 + c * 178;
            int ky = 232 + r * 76;
            if (x >= kx && x <= kx + 164 && y >= ky && y <= ky + 62) {
                st.ipKeyIdx = i;
                const char* chars = "123456789.0";
                if (i < 11) {
                    if (st.ipEditBuf.size() < 15) st.ipEditBuf.push_back(chars[i]);
                } else if (i == 11) {
                    if (!st.ipEditBuf.empty()) st.ipEditBuf.pop_back();
                } else if (i == 12) {
                    st.screen = ScreenMode::ModeView;
                } else if (i == 13) {
                    st.ipEditBuf.clear();
                } else if (i == 14) {
                    if (!st.ipEditBuf.empty()) SaveFixedIp(st.ipEditBuf);
                    st.screen = ScreenMode::ModeView;
                    triggerScan = true;
                }
                dirty = true;
                return;
            }
        }
        return;
    }

    // ModeView: Header <- Cambiar Modo [B] (x=20..246, y<=96)
    if (y <= 96 && x >= 20 && x <= 246) {
        triggerBackHome = true;
        return;
    }
    // Pill header derecha (Actualizar / Buscar) (x>=1048, y<=96)
    if (x >= 1048 && y <= 96) {
        triggerScan = true;
        return;
    }
    int pkgCount = st.ActivePkgCount();
    // Boton "Todos / Limpiar" en encabezado izquierdo (x=408..512, y=126..176)
    if (pkgCount > 0 && y >= 126 && y <= 176 && x >= 408 && x <= 512) {
        st.ToggleMarkAll();
        dirty = true;
        return;
    }
    // Botones scroll lista (si hay mas de 4 juegos)
    if (pkgCount > 4 && y >= 126 && y <= 176) {
        if (x >= 514 && x <= 562) {
            if (st.scrollOffset > 0) {
                --st.scrollOffset;
                if (st.selectedIdx >= st.scrollOffset + 4) {
                    st.selectedIdx = st.scrollOffset + 3;
                }
                dirty = true;
            }
            return;
        }
        if (x >= 563 && x <= 614) {
            int maxOffset = pkgCount - 4;
            if (st.scrollOffset < maxOffset) {
                ++st.scrollOffset;
                if (st.selectedIdx < st.scrollOffset) {
                    st.selectedIdx = st.scrollOffset;
                }
                dirty = true;
            }
            return;
        }
    }
    // Tarjetas de juegos (x=54..612, y=180..628)
    if (x >= 54 && x <= 612 && y >= 180 && y <= 628 && pkgCount > 0) {
        int slot = std::clamp((y - 186) / 112, 0, 3);
        int idx = st.scrollOffset + slot;
        if (idx >= 0 && idx < pkgCount) {
            bool hitCheckbox = (x <= 116);
            if (hitCheckbox || st.selectedIdx == idx) {
                st.selectedIdx = idx;
                st.ToggleMarked(idx);
            } else {
                st.selectedIdx = idx;
            }
            dirty = true;
        }
        return;
    }
    // Donde guardar: Disco USB / Memoria Consola (y=292..344)
    if (y >= 292 && y <= 344) {
        if (x >= 668 && x <= 947) {
            st.targetUsb = true;
            dirty = true;
            return;
        }
        if (x >= 948 && x <= 1226) {
            st.targetUsb = false;
            dirty = true;
            return;
        }
    }
    // Selector Metodo de copia (solo fuera de Modo SD) (y=345..384)
    if (st.source != PkgSource::SdCard && x >= 668 && x <= 1226 && y >= 345 && y <= 384) {
        st.mode = (st.mode == TransferMode::NetFsaMocha)
            ? TransferMode::DirectSyncSd
            : TransferMode::NetFsaMocha;
        dirty = true;
        return;
    }
    // Boton Instalar (y=388..456)
    if (x >= 664 && x <= 1230 && y >= 388 && y <= 456) {
        triggerInstall = true;
        return;
    }
    // En Modo Red: Boton tactil IP Manual (x=696..1198, y=566..616)
    if (st.source == PkgSource::NetworkPc && x >= 690 && x <= 1204 && y >= 560 && y <= 622) {
        triggerOpenIpKeypad = true;
    }
}

// =========================================================================
// Receptor de auto-actualizacion de WiiU_Transfer.wuhb en la Tarjeta SD
// (Puerto TCP/UDP 7333 para PC y Android por Red + Canal USB directo AOA)
// =========================================================================
constexpr uint16_t kSdUpdatePort = 7333;
constexpr const char* kSdWuhbPath   = "fs:/vol/external01/wiiu/apps/WiiU_Transfer.wuhb";
constexpr const char* kSdWuhbTmp    = "fs:/vol/external01/wiiu/apps/WiiU_Transfer.wuhb.new";
constexpr const char* kSdWuhbOldDup = "fs:/vol/external01/wiiu/apps/WiiU_Transfer_Update.wuhb";
constexpr const char* kSdStageDir   = "fs:/vol/external01/wiiu/apps/.wiiu_transfer_stage";
constexpr const char* kSdStageWuhb  = "fs:/vol/external01/wiiu/apps/.wiiu_transfer_stage/WiiU_Transfer.wuhb";

bool CopyFileRaw(const char* srcPath, const char* dstPath) {
    FILE* src = std::fopen(srcPath, "rb");
    FILE* dst = std::fopen(dstPath, "wb");
    if (!src || !dst) {
        if (src) std::fclose(src);
        if (dst) std::fclose(dst);
        return false;
    }
    uint8_t buf[64 * 1024];
    bool ok = true;
    while (true) {
        size_t r = std::fread(buf, 1, sizeof(buf), src);
        if (r == 0) break;
        if (std::fwrite(buf, 1, r, dst) != r) {
            ok = false;
            break;
        }
    }
    std::fclose(dst);
    std::fclose(src);
    return ok;
}

// Limpiar cualquier duplicado antiguo en /wiiu/apps/ para evitar conflictos de Aroma
void ReconcileSdSelfUpdateOnBoot() {
    std::remove(kSdWuhbOldDup);
    std::remove(kSdWuhbTmp);
}

bool FinalizeSdWuhbTemp(AppState& st, std::string& outErr, bool& outSavedToRoot) {
    outErr.clear();
    outSavedToRoot = false;
    FILE* chk = std::fopen(kSdWuhbTmp, "rb");
    if (!chk) {
        outErr = "No se pudo abrir archivo temporal en SD.";
        return false;
    }
    uint8_t hdr[4]{};
    size_t n = std::fread(hdr, 1, 4, chk);
    std::fclose(chk);
    if (n != 4 || hdr[0] != 'W' || hdr[1] != 'U' || hdr[2] != 'H' || hdr[3] != 'B') {
        std::remove(kSdWuhbTmp);
        outErr = "El archivo descargado no es un .wuhb valido.";
        return false;
    }

    // Metodo 1: intentar reemplazar directamente en /wiiu/apps/ si no esta bloqueado
    std::remove(kSdWuhbPath);
    if (std::rename(kSdWuhbTmp, kSdWuhbPath) == 0 || CopyFileRaw(kSdWuhbTmp, kSdWuhbPath)) {
        std::remove(kSdWuhbTmp);
        UpdateAllFreeSpace(st);
        return true;
    }

    // Metodo 2 (Aroma bloquea el .wuhb en ejecucion con EBUSY):
    // Guardar en la carpeta transitoria del plugin Aroma (.wiiu_transfer_stage)
    // para que WiiU_Transfer_Updater.wps lo reemplace automaticamente al salir al Menu Wii U.
    EnsureDirRecursive(kSdStageDir);
    std::remove(kSdStageWuhb);
    if (std::rename(kSdWuhbTmp, kSdStageWuhb) == 0 || CopyFileRaw(kSdWuhbTmp, kSdStageWuhb)) {
        std::remove(kSdWuhbTmp);
        outSavedToRoot = true;
        UpdateAllFreeSpace(st);
        return true;
    }

    char ebuf[80];
    std::snprintf(ebuf, sizeof(ebuf), "No se pudo guardar en SD (errno=%d).", errno);
    outErr = ebuf;
    std::remove(kSdWuhbTmp);
    return false;
}

bool TryApplyAoaSdUpdate(wutui::UiCanvas& ui, AppState& st) {
    if (!st.mtpConnected || !st.mtpDev.IsConnected()) return false;
    uint32_t updSize = 0;
    if (!st.mtpDev.CheckPendingWuhbUpdate(updSize) || updSize < 64 * 1024) {
        return false;
    }

    EnsureDirRecursive("fs:/vol/external01/wiiu/apps");
    FILE* fp = std::fopen(kSdWuhbTmp, "wb");
    if (!fp) return false;

    st.statusIsError = false;
    st.statusIsSuccess = false;
    st.statusLine = "Actualizando App Wii U en la SD (USB)...";
    st.subStatusLine = "Recibiendo nueva version desde tu Android...";
    st.progress = 0.0f;
    PresentDoubleBuffered(ui, st);

    uint8_t buf[12 * 1024];
    uint32_t offset = 0;
    bool ok = true;
    OSTime lastDraw = OSGetSystemTime();

    while (offset < updSize) {
        uint32_t want = std::min<uint32_t>(sizeof(buf), updSize - offset);
        uint32_t got = 0;
        if (!st.mtpDev.ReadWuhbUpdateChunk(offset, want, buf, got) || got == 0) {
            ok = false;
            break;
        }
        if (std::fwrite(buf, 1, got, fp) != got) {
            ok = false;
            break;
        }
        offset += got;
        st.progress = static_cast<float>(offset) / static_cast<float>(updSize);
        if (OSTicksToMilliseconds(OSGetSystemTime() - lastDraw) >= 120) {
            PresentDoubleBuffered(ui, st);
            lastDraw = OSGetSystemTime();
        }
    }
    std::fclose(fp);

    std::string finErr;
    bool savedRoot = false;
    if (ok && offset == updSize && FinalizeSdWuhbTemp(st, finErr, savedRoot)) {
        st.progress = 1.0f;
        st.statusIsSuccess = true;
        st.statusIsError = false;
        st.statusLine = savedRoot
            ? "Actualizacion lista! Sal con [+] al Menu Wii U."
            : "App Wii U actualizada en la SD!";
        st.subStatusLine = savedRoot
            ? "El plugin Aroma la reemplazara automaticamente al salir."
            : "Sal con [+] y vuelve a abrir para usar la nueva version.";
        return true;
    }

    std::remove(kSdWuhbTmp);
    st.statusIsError = true;
    st.statusIsSuccess = false;
    st.statusLine = "Error actualizando App en la SD.";
    st.subStatusLine = !finErr.empty() ? finErr : "Error recibiendo datos por USB.";
    return true;
}

class SdUpdateNetListener {
public:
    void Init() {
        udpSock_ = socket(AF_INET, SOCK_DGRAM, 0);
        if (udpSock_ >= 0) {
            int yes = 1;
            setsockopt(udpSock_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(kSdUpdatePort);
            addr.sin_addr.s_addr = INADDR_ANY;
            if (bind(udpSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
                close(udpSock_);
                udpSock_ = -1;
            }
        }

        tcpSock_ = socket(AF_INET, SOCK_STREAM, 0);
        if (tcpSock_ >= 0) {
            int yes = 1;
            setsockopt(tcpSock_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(kSdUpdatePort);
            addr.sin_addr.s_addr = INADDR_ANY;
            if (bind(tcpSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
                listen(tcpSock_, 2) < 0) {
                close(tcpSock_);
                tcpSock_ = -1;
            }
        }
    }

    void Shutdown() {
        if (udpSock_ >= 0) { close(udpSock_); udpSock_ = -1; }
        if (tcpSock_ >= 0) { close(tcpSock_); tcpSock_ = -1; }
    }

    void Poll(wutui::UiCanvas& ui, AppState& st, bool& dirty) {
        // 1. Responder descubrimiento UDP de PC/Android buscando la consola
        if (udpSock_ >= 0) {
            struct pollfd pfd{udpSock_, POLLIN, 0};
            if (poll(&pfd, 1, 0) > 0) {
                char buf[64]{};
                sockaddr_in from{};
                socklen_t fromLen = sizeof(from);
                ssize_t n = recvfrom(udpSock_, buf, sizeof(buf) - 1, 0,
                                     reinterpret_cast<sockaddr*>(&from), &fromLen);
                if (n > 0 && std::strncmp(buf, "WIIU_FIND_CONSOLE", 17) == 0) {
                    const char* reply = "WIIU_CONSOLE_HERE|2.0.9";
                    sendto(udpSock_, reply, std::strlen(reply), 0,
                           reinterpret_cast<sockaddr*>(&from), fromLen);
                }
            }
        }

        // 2. Aceptar push TCP de actualizacion .wuhb desde PC o Android
        if (tcpSock_ >= 0) {
            struct pollfd pfd{tcpSock_, POLLIN, 0};
            if (poll(&pfd, 1, 0) > 0) {
                sockaddr_in cliAddr{};
                socklen_t cliLen = sizeof(cliAddr);
                int cli = accept(tcpSock_, reinterpret_cast<sockaddr*>(&cliAddr), &cliLen);
                if (cli >= 0) {
                    HandlePushClient(cli, ui, st);
                    close(cli);
                    dirty = true;
                }
            }
        }
    }

private:
    void HandlePushClient(int cli, wutui::UiCanvas& ui, AppState& st) {
        uint8_t hdr[8]{};
        if (!RecvExact(cli, hdr, 8, 5000)) return;
        if (std::memcmp(hdr, "WUPU", 4) != 0) return;
        uint32_t sz = usbfat::Rd32LE(hdr + 4);
        if (sz < 64 * 1024 || sz > 32 * 1024 * 1024) {
            const char* err = "ERR_SIZE\n";
            send(cli, err, std::strlen(err), 0);
            return;
        }

        EnsureDirRecursive("fs:/vol/external01/wiiu/apps");
        FILE* fp = std::fopen(kSdWuhbTmp, "wb");
        if (!fp) {
            const char* err = "ERR_SD\n";
            send(cli, err, std::strlen(err), 0);
            return;
        }

        st.statusIsError = false;
        st.statusIsSuccess = false;
        st.statusLine = "Actualizando App Wii U en la SD (Red)...";
        st.subStatusLine = "Recibiendo WiiU_Transfer.wuhb...";
        st.progress = 0.0f;
        PresentDoubleBuffered(ui, st);

        uint8_t buf[32 * 1024];
        uint32_t gotTotal = 0;
        bool ok = true;
        OSTime lastDraw = OSGetSystemTime();

        while (gotTotal < sz) {
            uint32_t want = std::min<uint32_t>(sizeof(buf), sz - gotTotal);
            if (!RecvExact(cli, buf, want, 10000)) {
                ok = false;
                break;
            }
            if (std::fwrite(buf, 1, want, fp) != want) {
                ok = false;
                break;
            }
            gotTotal += want;
            st.progress = static_cast<float>(gotTotal) / static_cast<float>(sz);
            if (OSTicksToMilliseconds(OSGetSystemTime() - lastDraw) >= 120) {
                PresentDoubleBuffered(ui, st);
                lastDraw = OSGetSystemTime();
            }
        }
        std::fclose(fp);

        std::string finErr;
        bool savedRoot = false;
        if (ok && gotTotal == sz && FinalizeSdWuhbTemp(st, finErr, savedRoot)) {
            const char* okMsg = "OK\n";
            send(cli, okMsg, std::strlen(okMsg), 0);
            st.progress = 1.0f;
            st.statusIsSuccess = true;
            st.statusIsError = false;
            st.statusLine = savedRoot
                ? "Actualizacion lista! Sal con [+] al Menu Wii U."
                : "App Wii U actualizada en la SD!";
            st.subStatusLine = savedRoot
                ? "El plugin Aroma la reemplazara automaticamente al salir."
                : "Sal con [+] y vuelve a abrir para usar la nueva version.";
        } else {
            std::remove(kSdWuhbTmp);
            const char* err = "ERR_WRITE\n";
            send(cli, err, std::strlen(err), 0);
            st.statusIsError = true;
            st.statusIsSuccess = false;
            st.statusLine = "Error actualizando App en la SD.";
            st.subStatusLine = !finErr.empty() ? finErr : "Verifica la tarjeta SD e intenta nuevamente.";
        }
    }

    int udpSock_ = -1;
    int tcpSock_ = -1;
};

} // namespace

int main() {
    WHBProcInit();
    ACInitialize();

    static SocketMemoryBooster sockBooster;
    sockBooster.Init();

    wutui::UiCanvas ui;
    if (!ui.Init()) {
        ACFinalize();
        WHBProcShutdown();
        return 1;
    }

    // Mostrar pantalla de carga inmediatamente (misma imagen que el splash del .wuhb)
    ui.DrawSplashScreen();
    ui.Present();
    ui.DrawSplashScreen();
    ui.Present();

    InputManager input;
    input.Init();

    AppState st;
    bool sdMountedByUs = (WHBMountSdCard() != FALSE);
    wutlang::InitLanguage();
    ReconcileSdSelfUpdateOnBoot();

    // Inicializar audio solo con Tema de Fondo (sin sonido de Pantalla Inicio)
    wutaudio::AudioManager audio;
    audio.InitAxOnly();
    gAudioMgr = &audio;
    audio.LoadBgm();

    // Inicializar Mocha y espacio libre; arrancar en Pantalla Principal (Selector de 4 Modos)
    InitMochaFsa(st);
    UpdateAllFreeSpace(st);
    st.screen = ScreenMode::HomeSelector;
    st.homeIdx = 0;

    // Pasar directo a la pantalla principal y comenzar a reproducir "Tema de Fondo" en bucle
    audio.StartBgm();
    PresentDoubleBuffered(ui, st);
    input.Flush();

    SdUpdateNetListener sdUpdater;
    sdUpdater.Init();
    OSTime lastAoaUpdCheck = OSGetSystemTime();
    OSTime lastHotplugPoll = OSGetSystemTime();

    int redrawFrames = 2;

    while (WHBProcIsRunning()) {
        audio.Update(ui.HasForeground());
        bool triggerScan = false;
        bool triggerEnterMode = false;
        bool triggerBackHome = false;
        bool triggerOpenIpKeypad = false;
        bool triggerInstall = false;
        bool dirty = false;

        // Atender solicitudes de auto-actualizacion de la App en la SD (Red TCP/UDP 7333 y USB AOA)
        sdUpdater.Poll(ui, st, dirty);
        if (st.mtpConnected && st.mtpDev.IsConnected() &&
            OSTicksToMilliseconds(OSGetSystemTime() - lastAoaUpdCheck) >= 2000) {
            lastAoaUpdCheck = OSGetSystemTime();
            if (TryApplyAoaSdUpdate(ui, st)) {
                dirty = true;
            }
        }

        // Deteccion en caliente (Hot-Plug y Hot-Unplug) en Modo USB y Modo Android cada 1.8 s
        if (st.screen == ScreenMode::ModeView && !st.installing &&
            OSTicksToMilliseconds(OSGetSystemTime() - lastHotplugPoll) >= 1800) {
            lastHotplugPoll = OSGetSystemTime();
            if (st.source == PkgSource::UsbFat) {
                if (st.usbFatConnected) {
                    if (!st.usbFat.CheckAlive()) {
                        st.usbFatConnected = false;
                        st.usbPkgs.clear();
                        st.usbFatDevPath.clear();
                        st.selectedIdx = 0;
                        st.scrollOffset = 0;
                        st.statusIsError = true;
                        st.statusIsSuccess = false;
                        st.statusLine = wutlang::Tr("Memoria USB desconectada.", "USB Drive unplugged.");
                        st.subStatusLine = wutlang::Tr("Conecta una Memoria USB para detectar juegos automaticamente.",
                                                       "Plug in a USB Drive to auto-detect games.");
                        dirty = true;
                    }
                } else if (st.mochaUnlocked && st.fsaRawHandle >= 0) {
                    std::string devPath, diag;
                    if (st.usbFat.ProbeAndMount(st.fsaRawHandle, devPath, diag)) {
                        st.usbFatConnected = true;
                        st.usbFatDevPath = devPath;
                        st.usbPkgs.clear();
                        st.usbFat.ScanWupPackages(st.usbPkgs);
                        st.selectedIdx = 0;
                        st.scrollOffset = 0;
                        st.statusIsError = false;
                        st.statusIsSuccess = true;
                        st.statusLine = std::string(wutlang::Tr("Memoria USB detectada (", "USB Drive detected (")) + st.usbFat.FsName() + ")";
                        st.subStatusLine = st.usbPkgs.empty()
                            ? wutlang::Tr("Copia tus carpetas de juegos en la Memoria USB.",
                                          "Copy your game folders onto the USB Drive.")
                            : (std::to_string(st.usbPkgs.size()) +
                               wutlang::Tr(" juego(s) listo(s) para instalar.", " game(s) ready to install."));
                        dirty = true;
                    }
                }
            } else if (st.source == PkgSource::AndroidMtp) {
                if (st.mtpConnected) {
                    if (!st.mtpDev.CheckAlive()) {
                        st.mtpConnected = false;
                        st.mtpPkgs.clear();
                        st.mtpDeviceName.clear();
                        st.selectedIdx = 0;
                        st.scrollOffset = 0;
                        st.statusIsError = true;
                        st.statusIsSuccess = false;
                        st.statusLine = wutlang::Tr("Android desconectado.", "Android unplugged.");
                        st.subStatusLine = wutlang::Tr("Conecta tu Android por cable USB con la App abierta.",
                                                       "Plug your Android via USB cable with the App open.");
                        dirty = true;
                    }
                } else {
                    std::string devName, diag;
                    if (st.mtpDev.ProbeAndConnect(devName, diag)) {
                        st.mtpConnected = true;
                        st.mtpDeviceName = devName;
                        st.mtpPkgs.clear();
                        std::string scanDiag;
                        st.mtpDev.ScanWupPackages(st.mtpPkgs, scanDiag);
                        st.selectedIdx = 0;
                        st.scrollOffset = 0;
                        st.statusIsError = false;
                        st.statusIsSuccess = true;
                        st.statusLine = std::string(wutlang::Tr("Android conectado (", "Android connected (")) + devName + ")";
                        st.subStatusLine = st.mtpPkgs.empty()
                            ? wutlang::Tr("Elige tu carpeta de juegos en la App Android.",
                                          "Choose your games folder in the Android App.")
                            : (std::to_string(st.mtpPkgs.size()) +
                               wutlang::Tr(" juego(s) listo(s) en Android.", " game(s) ready on Android."));
                        dirty = true;
                    }
                }
            }
        }

        if (ui.HasForeground()) {
            InputSnapshot in = input.Poll(true);

            if (in.triggered & ACT_MUTE) {
                audio.ToggleMuted();
                dirty = true;
            }
            if (in.triggered & ACT_LANG) {
                wutlang::ToggleLanguage();
                dirty = true;
            }
            if (in.triggered & ACT_EXIT) {
                SYSLaunchMenu();
            }

            if (st.screen == ScreenMode::HomeSelector) {
                if (in.triggered & (ACT_LEFT | ACT_RIGHT)) {
                    st.homeIdx ^= 1;
                    dirty = true;
                }
                if (in.triggered & (ACT_UP | ACT_DOWN)) {
                    st.homeIdx ^= 2;
                    dirty = true;
                }
                if (in.triggered & ACT_A) {
                    triggerEnterMode = true;
                }
            } else if (st.screen == ScreenMode::IpKeypad) {
                if (in.triggered & ACT_LEFT)  { st.ipKeyIdx = (st.ipKeyIdx + 14) % 15; dirty = true; }
                if (in.triggered & ACT_RIGHT) { st.ipKeyIdx = (st.ipKeyIdx + 1) % 15; dirty = true; }
                if (in.triggered & ACT_UP)    { st.ipKeyIdx = (st.ipKeyIdx + 12) % 15; dirty = true; }
                if (in.triggered & ACT_DOWN)  { st.ipKeyIdx = (st.ipKeyIdx + 3) % 15; dirty = true; }
                if (in.triggered & ACT_B) {
                    st.screen = ScreenMode::ModeView;
                    dirty = true;
                }
                if (in.triggered & ACT_A) {
                    const char* chars = "123456789.0";
                    if (st.ipKeyIdx < 11) {
                        if (st.ipEditBuf.size() < 15) st.ipEditBuf.push_back(chars[st.ipKeyIdx]);
                    } else if (st.ipKeyIdx == 11) {
                        if (!st.ipEditBuf.empty()) st.ipEditBuf.pop_back();
                    } else if (st.ipKeyIdx == 12) {
                        st.screen = ScreenMode::ModeView;
                    } else if (st.ipKeyIdx == 13) {
                        st.ipEditBuf.clear();
                    } else if (st.ipKeyIdx == 14) {
                        if (!st.ipEditBuf.empty()) SaveFixedIp(st.ipEditBuf);
                        st.screen = ScreenMode::ModeView;
                        triggerScan = true;
                    }
                    dirty = true;
                }
            } else {
                // ScreenMode::ModeView
                int pkgCount = st.ActivePkgCount();
                if ((in.repeated & ACT_DOWN) && pkgCount > 0) {
                    st.selectedIdx = in.isRepeatPulse
                        ? std::min(pkgCount - 1, st.selectedIdx + 1)
                        : ((st.selectedIdx + 1) % pkgCount);
                    st.ClampSelection();
                    dirty = true;
                } else if ((in.repeated & ACT_UP) && pkgCount > 0) {
                    st.selectedIdx = in.isRepeatPulse
                        ? std::max(0, st.selectedIdx - 1)
                        : ((st.selectedIdx - 1 + pkgCount) % pkgCount);
                    st.ClampSelection();
                    dirty = true;
                }

                if (in.triggered & ACT_LEFT) {
                    if (!st.targetUsb) { st.targetUsb = true; dirty = true; }
                } else if (in.triggered & ACT_RIGHT) {
                    if (st.targetUsb) { st.targetUsb = false; dirty = true; }
                }

                if ((in.triggered & ACT_MARK) && pkgCount > 0) {
                    st.ToggleMarked(st.selectedIdx);
                    dirty = true;
                }
                if ((in.triggered & ACT_MARK_ALL) && pkgCount > 0) {
                    st.ToggleMarkAll();
                    dirty = true;
                }
                if (st.source != PkgSource::SdCard && (in.triggered & (ACT_MODE_L | ACT_MODE_R))) {
                    st.mode = (st.mode == TransferMode::NetFsaMocha)
                        ? TransferMode::DirectSyncSd
                        : TransferMode::NetFsaMocha;
                    dirty = true;
                }
                if (in.triggered & ACT_B) {
                    triggerBackHome = true;
                }
                if (st.source == PkgSource::NetworkPc && (in.triggered & ACT_X)) {
                    triggerOpenIpKeypad = true;
                }
                if (in.triggered & ACT_Y) {
                    triggerScan = true;
                }
                if (in.triggered & ACT_A) {
                    triggerInstall = true;
                }
            }

            if (in.touchTap) {
                HandleTouch(in.tapX, in.tapY, st, triggerScan, triggerEnterMode,
                            triggerBackHome, triggerOpenIpKeypad, triggerInstall, dirty);
            }
        }

        if (triggerBackHome) {
            st.screen = ScreenMode::HomeSelector;
            st.homeIdx = static_cast<int>(st.source);
            dirty = true;
        }

        if (triggerOpenIpKeypad) {
            std::string saved;
            if (TryReadFixedIp(saved)) st.ipEditBuf = saved;
            else if (!st.serverIp.empty()) st.ipEditBuf = st.serverIp;
            st.ipKeyIdx = 0;
            st.screen = ScreenMode::IpKeypad;
            dirty = true;
        }

        if (triggerEnterMode) {
            st.source = static_cast<PkgSource>(std::clamp(st.homeIdx, 0, 3));
            st.screen = ScreenMode::ModeView;
            st.selectedIdx = 0;
            st.scrollOffset = 0;
            st.progress = 0.0f;
            triggerScan = true; // Deteccion automatica inmediata al entrar a cualquiera de los 4 modos
            dirty = true;
        }

        if (triggerScan && st.screen == ScreenMode::ModeView) {
            st.statusIsError = false;
            st.statusIsSuccess = false;
            lastHotplugPoll = OSGetSystemTime();
            if (st.source == PkgSource::SdCard) {
                st.statusLine = wutlang::Tr("Escaneando SD:/install/...", "Scanning SD:/install/...");
                st.subStatusLine.clear();
                PresentDoubleBuffered(ui, st);
                ScanSdPackages(st);
            } else if (st.source == PkgSource::UsbFat) {
                st.statusLine = wutlang::Tr("Buscando Memoria USB...", "Scanning for USB Drive...");
                st.subStatusLine = wutlang::Tr("Detectando exFAT, FAT32, NTFS o FAT...",
                                               "Detecting exFAT, FAT32, NTFS or FAT...");
                PresentDoubleBuffered(ui, st);
                ScanUsbPendrive(st);
            } else if (st.source == PkgSource::AndroidMtp) {
                st.statusLine = wutlang::Tr("Buscando Android por USB (AOA)...", "Scanning for Android via USB (AOA)...");
                st.subStatusLine = wutlang::Tr("Abre la App Android y acepta el aviso USB si aparece.",
                                               "Open the Android App and accept the USB prompt if shown.");
                PresentDoubleBuffered(ui, st);
                ScanAndroidMtp(st);
            } else {
                st.statusLine = wutlang::Tr("Buscando juegos en Red (PC o Android)...",
                                            "Scanning for Network games (PC or Android)...");
                st.subStatusLine.clear();
                PresentDoubleBuffered(ui, st);
                if (DiscoverServer(st)) {
                    if (FetchPackageList(st)) {
                        st.statusIsSuccess = true;
                        st.statusLine = std::string(wutlang::Tr("Conectado por Red a ", "Connected over Network to ")) + st.serverHost;
                        st.subStatusLine = std::to_string(st.pkgs.size()) +
                                           wutlang::Tr(" juego(s) encontrado(s).", " game(s) found.");
                    } else {
                        st.statusIsError = true;
                        st.statusLine = wutlang::Tr("PC detectado, pero fallo la conexion TCP (7331).",
                                                    "PC found, but TCP connection failed (port 7331).");
                        st.subStatusLine = wutlang::Tr("Permite el puerto 7331 en el Firewall o pulsa [X] IP Manual.",
                                                       "Allow port 7331 in Windows Firewall or press [X] Manual IP.");
                    }
                } else {
                    st.statusIsError = true;
                    st.statusLine = wutlang::Tr("No se encontro PC ni Android en la Red.",
                                                "No PC or Android server found on Network.");
                    st.subStatusLine = wutlang::Tr("Pulsa [X] para ingresar la IP Manual o verifica el Firewall.",
                                                   "Press [X] to enter Manual IP or check your Firewall.");
                }
            }
            input.Flush();
            dirty = true;
        }

        if (triggerInstall && st.screen == ScreenMode::ModeView && st.ActiveSourceConnected() && st.ActivePkgCount() > 0) {
            RunInstallQueue(ui, st, input);
            dirty = true;
        }

        if (ui.ConsumeResumedFlag()) {
            input.Flush();
            dirty = true;
        }
        if (dirty) redrawFrames = 2;
        if (redrawFrames > 0 && ui.HasForeground()) {
            DrawUI(ui, st);
            --redrawFrames;
        }

        OSSleepTicks(OSMillisecondsToTicks(16));
    }

    gAudioMgr = nullptr;
    audio.Shutdown();
    input.Shutdown();
    sdUpdater.Shutdown();
    ShutdownMochaFsa(st);
    if (sdMountedByUs) WHBUnmountSdCard();
    ui.Shutdown();
    ACFinalize();
    WHBProcShutdown();
    return 0;
}
