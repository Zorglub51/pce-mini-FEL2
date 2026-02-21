/*
 * pce-fel-tool.c — All-in-one PC Engine Mini / TurboGrafx-16 Mini FEL tool
 *
 * WHAT THIS DOES:
 *   The PC Engine Mini (and TurboGrafx-16 Mini) uses an Allwinner R16 SoC
 *   (also known as A33 family, SoC ID 0x1667). During its boot ROM phase,
 *   the device briefly presents itself on USB with VID 0x1F3A / PID 0xEFE8.
 *   This tool catches that brief window and sends a special USB packet that
 *   forces the device to stay in "FEL mode" — a low-level service mode used
 *   for firmware recovery, modification, and development.
 *
 * WHY IT'S NEEDED:
 *   On Windows, two problems make it hard to catch the FEL device:
 *
 *   1. USB Selective Suspend — Windows may power-manage USB ports, adding
 *      latency that causes it to miss the brief FEL device appearance.
 *
 *   2. No WinUSB driver — Windows doesn't know how to talk to the raw USB
 *      device without a WinUSB driver pre-installed (normally done via Zadig,
 *      but this tool automates it).
 *
 *   This tool fixes both issues, then detects and triggers FEL mode, all
 *   from a single ~50KB .exe with no dependencies.
 *
 * HOW IT WORKS (5 steps):
 *   1. Checks if USB Selective Suspend is enabled; offers to disable it
 *   2. Checks if a WinUSB driver is installed for the FEL device; offers
 *      to generate and install one via pnputil
 *   3. Polls for the FEL device (VID 1F3A / PID EFE8) using SetupAPI
 *   4. Sends a 31-byte SCSI CBW (Command Block Wrapper) that prevents
 *      the boot ROM from continuing, keeping the device in FEL mode
 *   5. Re-opens the device (it re-enumerates with different endpoints)
 *      and queries the FEL version to confirm success
 *
 * USB PROTOCOL NOTES:
 *   - The FEL trigger packet is a SCSI CBW (starts with "USBC" magic)
 *   - After the trigger, the device re-enumerates on USB:
 *       Before: endpoints OUT=0x02, IN=0x81
 *       After:  endpoints OUT=0x01, IN=0x82
 *   - The version query uses Allwinner's proprietary AWUC protocol:
 *       AWUC = "Allwinner USB Communication" transport header (32 bytes)
 *       AWUS = "Allwinner USB Status" response (13 bytes)
 *       Each FEL command requires 3 phases (9 USB bulk transfers total):
 *         Phase 1: AWUC WRITE header + FEL request + AWUS status
 *         Phase 2: AWUC READ header  + response data + AWUS status
 *         Phase 3: AWUC READ header  + FEL status   + AWUS status
 *
 * BUILD (MinGW cross-compile from WSL2):
 *   x86_64-w64-mingw32-gcc -O2 -s -o pce-fel-tool.exe pce-fel-tool.c \
 *       -lsetupapi -lwinusb -lole32
 *
 * LIBRARIES USED (all Windows system DLLs, no third-party dependencies):
 *   - setupapi.dll: USB device enumeration (SetupDi* functions)
 *   - winusb.dll:   USB bulk I/O (WinUsb_* functions)
 *   - kernel32.dll: File handles, process management
 */

#define WIN32_LEAN_AND_MEAN
#define INITGUID
#include <windows.h>
#include <setupapi.h>
#include <winusb.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ═══════════════════════════════════════════════════════════════
 *  Constants
 * ═══════════════════════════════════════════════════════════════ */

/* Allwinner FEL device USB identifiers */
#define TARGET_VID  0x1F3A
#define TARGET_PID  0xEFE8

/* Timeouts */
#define USB_TIMEOUT_MS   1000   /* Per-transfer timeout for bulk I/O */
#define POLL_INTERVAL_MS 250    /* How often to check for device appearance */

/*
 * Discovered USB endpoint addresses — populated by open_device().
 *
 * These change when the device re-enumerates after the FEL trigger:
 *   Boot ROM state: OUT=0x02, IN=0x81
 *   FEL mode:       OUT=0x01, IN=0x82
 *
 * We discover them dynamically rather than hardcoding, because different
 * firmware versions or SoC variants could use different addresses.
 */
static UCHAR ep_out = 0;
static UCHAR ep_in  = 0;

/*
 * Windows power management GUIDs for USB selective suspend.
 *
 * These identify the specific power setting within the active power scheme:
 *   USB_SUBGROUP  = "USB settings" subgroup
 *   SUSPEND_SETTING = "USB selective suspend setting" within that subgroup
 *
 * Used with powercfg.exe to query and modify the setting.
 */
static const char USB_SUBGROUP[]    = "2a737441-1930-4402-8d77-b2bebba308a3";
static const char SUSPEND_SETTING[] = "48e6b7a6-50f5-4782-a5d4-53bb8f07e226";

/*
 * GUID_DEVINTERFACE_USB_DEVICE — standard Windows device interface GUID
 * for USB devices. Our WinUSB .inf file registers this same GUID, which
 * allows SetupAPI to find the device by enumerating this interface class.
 */
DEFINE_GUID(GUID_DEVINTERFACE_USB_DEVICE,
    0xa5dcbf10, 0x6530, 0x11d2,
    0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed);

/*
 * FEL trigger packet — 31-byte SCSI Command Block Wrapper (CBW).
 *
 * Structure (USB Mass Storage Bulk-Only Transport):
 *   Bytes 0-3:   "USBC" signature (0x55534243)
 *   Bytes 4-7:   Tag ("JSHK")
 *   Bytes 8-11:  Data transfer length (0x20 = 32 bytes)
 *   Byte 12:     Flags (0x00 = OUT direction)
 *   Byte 13:     LUN (0x00)
 *   Byte 14:     CB length (0x02 — only 2 bytes of the command block are used)
 *   Bytes 15-16: Command opcode (0xF8, 0x02)
 *   Bytes 17-30: Padding (zeros)
 *
 * When the Allwinner boot ROM receives this specific CBW, it enters FEL
 * mode instead of continuing normal boot. The device then re-enumerates
 * on USB with different endpoint addresses, ready for FEL commands.
 */
static const unsigned char FEL_PACKET[31] = {
    0x55, 0x53, 0x42, 0x43,   /* "USBC" — CBW signature */
    0x4A, 0x53, 0x48, 0x4B,   /* Tag: "JSHK" */
    0x20, 0x00, 0x00, 0x00,   /* Data transfer length: 32 */
    0x00,                      /* Flags: OUT */
    0x00,                      /* LUN: 0 */
    0x02,                      /* CB length: 2 */
    0xF8, 0x02,                /* Command: 0xF8 0x02 (FEL trigger) */
    0x00, 0x00, 0x00, 0x00,   /* Padding */
    0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
    0x00, 0x00
};

/*
 * Allwinner AWUC protocol constants.
 *
 * AWUC (Allwinner USB Communication) is a simple transport protocol used
 * on top of USB bulk transfers. Every FEL operation follows this pattern:
 *
 *   1. Host sends 32-byte AWUC header (direction + payload size)
 *   2. Host sends or receives the payload data
 *   3. Host reads 13-byte AWUS (Allwinner USB Status) acknowledgement
 *
 * AW_USB_READ  (0x11): Header indicates host wants to READ data from device
 * AW_USB_WRITE (0x12): Header indicates host wants to WRITE data to device
 */
#define AW_USB_READ    0x11
#define AW_USB_WRITE   0x12

/*
 * FEL command IDs (sent inside the 16-byte FEL request payload).
 * We only use VERSION here; the others are listed for reference.
 */
#define AW_FEL_VERSION 0x001   /* Get SoC version info (32-byte response) */
/* #define AW_FEL_1_WRITE  0x101 */  /* Write to device memory */
/* #define AW_FEL_1_EXEC   0x102 */  /* Execute code at address */
/* #define AW_FEL_1_READ   0x103 */  /* Read from device memory */


/* ═══════════════════════════════════════════════════════════════
 *  Helper functions
 * ═══════════════════════════════════════════════════════════════ */

/*
 * Run a Windows command via _popen() and capture stdout.
 * Used for powercfg and pnputil commands.
 * Returns the process exit code, or -1 on failure.
 */
static int run_cmd(const char *cmd, char *buf, size_t bufsize)
{
    if (buf && bufsize > 0) buf[0] = '\0';

    FILE *fp = _popen(cmd, "r");
    if (!fp) return -1;

    if (buf) {
        size_t off = 0;
        while (off < bufsize - 1) {
            size_t n = fread(buf + off, 1, bufsize - 1 - off, fp);
            if (n == 0) break;
            off += n;
        }
        buf[off] = '\0';
    }

    return _pclose(fp);
}

/* Case-insensitive substring search. Returns 1 if needle is found. */
static int stristr(const char *haystack, const char *needle)
{
    if (!haystack || !needle) return 0;
    size_t nlen = strlen(needle);
    size_t hlen = strlen(haystack);
    if (nlen > hlen) return 0;
    for (size_t i = 0; i <= hlen - nlen; i++) {
        if (_strnicmp(haystack + i, needle, nlen) == 0) return 1;
    }
    return 0;
}


/* ═══════════════════════════════════════════════════════════════
 *  Step 1: USB Selective Suspend check & fix
 * ═══════════════════════════════════════════════════════════════
 *
 * USB Selective Suspend is a Windows power-saving feature that allows
 * the OS to put individual USB ports into a low-power state when idle.
 * While good for battery life, it adds wake-up latency that can cause
 * Windows to miss the very brief window (~1 second) during which the
 * PC Engine Mini presents its FEL device on USB.
 *
 * We use powercfg.exe to check and disable it:
 *   - /query: reads the current setting value (0=disabled, 1=enabled)
 *   - /SETACVALUEINDEX: sets the value for AC (plugged in) power
 *   - /SETDCVALUEINDEX: sets the value for DC (battery) power
 *   - /SETACTIVE: applies the changes to the active power scheme
 */
static void check_usb_suspend(void)
{
    char buf[4096];
    int ac_enabled = 0, dc_enabled = 0;

    printf("=== USB Selective Suspend Check ===\n\n");

    char cmd[512];
    snprintf(cmd, sizeof(cmd),
        "powercfg /query SCHEME_CURRENT %s %s",
        USB_SUBGROUP, SUSPEND_SETTING);

    if (run_cmd(cmd, buf, sizeof(buf)) != 0) {
        printf("Could not query USB suspend state. Skipping.\n\n");
        return;
    }

    /* Parse powercfg output for lines like:
     *   "Current AC Power Setting Index: 0x00000001"  (1 = enabled)
     *   "Current DC Power Setting Index: 0x00000000"  (0 = disabled) */
    char *line = strtok(buf, "\n");
    while (line) {
        while (*line == ' ') line++;
        if (stristr(line, "Current AC Power Setting Index:") && strstr(line, "0x00000001"))
            ac_enabled = 1;
        if (stristr(line, "Current DC Power Setting Index:") && strstr(line, "0x00000001"))
            dc_enabled = 1;
        line = strtok(NULL, "\n");
    }

    if (!ac_enabled && !dc_enabled) {
        printf("USB selective suspend is already DISABLED. Good.\n\n");
        return;
    }

    printf("USB selective suspend state:\n");
    printf("  AC power: %s\n", ac_enabled ? "ENABLED (needs fix)" : "Disabled");
    printf("  DC power: %s\n", dc_enabled ? "ENABLED (needs fix)" : "Disabled");
    printf("\nDisable USB selective suspend? This requires admin privileges. [Y/n] ");
    fflush(stdout);

    char resp[16];
    if (fgets(resp, sizeof(resp), stdin) && (resp[0] == 'n' || resp[0] == 'N')) {
        printf("Skipping. WARNING: Device detection may be unreliable.\n\n");
        return;
    }

    if (ac_enabled) {
        printf("  Disabling on AC power... ");
        snprintf(cmd, sizeof(cmd),
            "powercfg /SETACVALUEINDEX SCHEME_CURRENT %s %s 0",
            USB_SUBGROUP, SUSPEND_SETTING);
        if (run_cmd(cmd, NULL, 0) == 0) printf("OK\n");
        else printf("FAILED\n");
    }
    if (dc_enabled) {
        printf("  Disabling on DC power... ");
        snprintf(cmd, sizeof(cmd),
            "powercfg /SETDCVALUEINDEX SCHEME_CURRENT %s %s 0",
            USB_SUBGROUP, SUSPEND_SETTING);
        if (run_cmd(cmd, NULL, 0) == 0) printf("OK\n");
        else printf("FAILED\n");
    }

    printf("  Activating power scheme... ");
    if (run_cmd("powercfg /SETACTIVE SCHEME_CURRENT", NULL, 0) == 0)
        printf("OK\n");
    else
        printf("FAILED\n");

    printf("USB selective suspend has been DISABLED.\n\n");
}


/* ═══════════════════════════════════════════════════════════════
 *  Step 2: WinUSB driver check & install
 * ═══════════════════════════════════════════════════════════════
 *
 * Windows needs a driver to communicate with USB devices. For raw USB
 * access (bulk transfers), WinUSB is the standard Microsoft driver.
 * Normally you'd install it manually via Zadig, but this tool does it
 * automatically by:
 *
 *   1. Checking if a driver for VID_1F3A&PID_EFE8 already exists in the
 *      Windows driver store (via pnputil /enum-drivers)
 *
 *   2. If not found, generating a minimal .inf file at runtime that tells
 *      Windows to bind the WinUSB driver to our device. The .inf uses:
 *        - Class: USBDevice
 *        - ClassGUID: {88bae032-5a81-49f0-bc3d-a4ff138216d6}
 *        - DeviceInterfaceGUID: {a5dcbf10-6530-11d2-901f-00c04fb951ed}
 *
 *   3. Installing it via pnputil /add-driver /install
 *
 * This requires Administrator privileges.
 */

/* Check if a WinUSB driver for our device is already in the driver store. */
static int driver_installed(void)
{
    char buf[32768];

    /* Check driver store for any driver mentioning our VID/PID */
    if (run_cmd("pnputil /enum-drivers", buf, sizeof(buf)) != 0)
        return 0;
    if (stristr(buf, "1F3A") && stristr(buf, "EFE8"))
        return 1;

    /* Also check known device instances (device may have been seen before) */
    if (run_cmd("pnputil /enum-devices /connected /disconnected", buf, sizeof(buf)) != 0)
        return 0;
    if (stristr(buf, "VID_1F3A") && stristr(buf, "PID_EFE8") &&
        (stristr(buf, "winusb") || stristr(buf, "88bae032-5a81-49f0-bc3d-a4ff138216d6")))
        return 1;

    return 0;
}

static void install_driver(void)
{
    printf("=== WinUSB Driver Check ===\n\n");

    if (driver_installed()) {
        printf("WinUSB driver for USB\\VID_1F3A&PID_EFE8 is already installed. Good.\n\n");
        return;
    }

    printf("No WinUSB driver found for USB\\VID_1F3A&PID_EFE8.\n");
    printf("Install WinUSB driver? This requires admin privileges. [Y/n] ");
    fflush(stdout);

    char resp[16];
    if (fgets(resp, sizeof(resp), stdin) && (resp[0] == 'n' || resp[0] == 'N')) {
        printf("Skipping. WARNING: Device will not be accessible.\n\n");
        return;
    }

    /* Create temp directory for the .inf file */
    char tmp_dir[MAX_PATH];
    char inf_path[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp_dir);
    strncat(tmp_dir, "pce-fel-winusb\\", MAX_PATH - strlen(tmp_dir) - 1);
    CreateDirectoryA(tmp_dir, NULL);
    snprintf(inf_path, MAX_PATH, "%spce-fel-winusb.inf", tmp_dir);

    printf("  Generating WinUSB .inf file... ");
    FILE *f = fopen(inf_path, "w");
    if (!f) { printf("FAILED (cannot create %s)\n\n", inf_path); return; }

    /*
     * Write a minimal WinUSB .inf driver file.
     * This tells Windows: "when you see USB\VID_1F3A&PID_EFE8, use WinUSB."
     * The DeviceInterfaceGUID allows SetupAPI to find the device later.
     */
    fprintf(f,
        "; pce-fel-winusb.inf\n"
        "; WinUSB driver for Allwinner FEL device (PC Engine Mini)\n"
        "\n"
        "[Version]\n"
        "Signature   = \"$Windows NT$\"\n"
        "Class       = USBDevice\n"
        "ClassGUID   = {88bae032-5a81-49f0-bc3d-a4ff138216d6}\n"
        "Provider    = %%ProviderName%%\n"
        "CatalogFile = pce-fel-winusb.cat\n"
        "DriverVer   = 02/21/2026,1.0.0.0\n"
        "PnpLockdown = 1\n"
        "\n"
        "[Manufacturer]\n"
        "%%MfgName%% = Device_WinUSB,NTamd64\n"
        "\n"
        "[Device_WinUSB.NTamd64]\n"
        "%%DeviceName%% = USB_Install, USB\\VID_1F3A&PID_EFE8\n"
        "\n"
        "[USB_Install]\n"
        "Include = winusb.inf\n"
        "Needs   = WINUSB.NT\n"
        "\n"
        "[USB_Install.Services]\n"
        "Include = winusb.inf\n"
        "Needs   = WINUSB.NT.Services\n"
        "\n"
        "[USB_Install.HW]\n"
        "AddReg = Dev_AddReg\n"
        "\n"
        "[Dev_AddReg]\n"
        "HKR,,DeviceInterfaceGUIDs,0x10000,\"{a5dcbf10-6530-11d2-901f-00c04fb951ed}\"\n"
        "\n"
        "[Strings]\n"
        "ProviderName = \"PCE FEL Tool\"\n"
        "MfgName      = \"Allwinner Technology\"\n"
        "DeviceName   = \"Allwinner FEL Device (PC Engine Mini)\"\n"
    );
    fclose(f);
    printf("OK\n");

    printf("  Installing driver via pnputil... ");
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "pnputil /add-driver \"%s\" /install", inf_path);
    char out[4096];
    int rc = run_cmd(cmd, out, sizeof(out));
    if (rc == 0) {
        printf("OK\n");
        /* Print relevant output lines from pnputil */
        char *ln = strtok(out, "\n");
        while (ln) {
            while (*ln == ' ') ln++;
            if (strlen(ln) > 0 && !stristr(ln, "Microsoft"))
                printf("    %s\n", ln);
            ln = strtok(NULL, "\n");
        }
        printf("WinUSB driver installed successfully.\n\n");
    } else {
        printf("FAILED\n  You may need to run this tool as Administrator.\n\n");
    }

    /* Clean up temp files */
    DeleteFileA(inf_path);
    RemoveDirectoryA(tmp_dir);
}


/* ═══════════════════════════════════════════════════════════════
 *  Steps 3-5: Device detection, FEL trigger, and verification
 * ═══════════════════════════════════════════════════════════════ */

/*
 * Find the WinUSB device path for our VID/PID using SetupAPI.
 *
 * SetupAPI is the Windows API for enumerating Plug and Play devices.
 * We enumerate all USB device interfaces and check each device path
 * for our VID/PID string (e.g., "vid_1f3a&pid_efe8").
 *
 * Returns a malloc'd device path string (caller must free), or NULL
 * if the device is not currently connected.
 */
static char *find_device_path(void)
{
    HDEVINFO dev_info = SetupDiGetClassDevsA(
        &GUID_DEVINTERFACE_USB_DEVICE, NULL, NULL,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);

    if (dev_info == INVALID_HANDLE_VALUE)
        return NULL;

    SP_DEVICE_INTERFACE_DATA iface_data;
    iface_data.cbSize = sizeof(iface_data);

    /* Build the VID/PID substring to search for in device paths */
    char needle[64];
    snprintf(needle, sizeof(needle), "vid_%04x&pid_%04x", TARGET_VID, TARGET_PID);

    for (DWORD i = 0; ; i++) {
        if (!SetupDiEnumDeviceInterfaces(dev_info, NULL,
                &GUID_DEVINTERFACE_USB_DEVICE, i, &iface_data))
            break;

        /* First call with NULL buffer to get required size */
        DWORD req_size = 0;
        SetupDiGetDeviceInterfaceDetailA(dev_info, &iface_data, NULL, 0,
            &req_size, NULL);

        /* Allocate and fill the detail structure */
        PSP_DEVICE_INTERFACE_DETAIL_DATA_A detail =
            (PSP_DEVICE_INTERFACE_DETAIL_DATA_A)malloc(req_size);
        if (!detail) continue;
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);

        if (SetupDiGetDeviceInterfaceDetailA(dev_info, &iface_data,
                detail, req_size, NULL, NULL)) {
            /* Check if this device path contains our VID/PID */
            if (stristr(detail->DevicePath, needle)) {
                char *path = _strdup(detail->DevicePath);
                free(detail);
                SetupDiDestroyDeviceInfoList(dev_info);
                return path;
            }
        }
        free(detail);
    }

    SetupDiDestroyDeviceInfoList(dev_info);
    return NULL;
}

/*
 * Open a WinUSB device by its device path.
 *
 * This involves two steps:
 *   1. CreateFile() to get a file handle to the device
 *   2. WinUsb_Initialize() to get a WinUSB interface handle
 *
 * After initialization, we query the device's interface descriptor to
 * discover the actual bulk endpoint addresses. This is important because
 * the endpoints change when the device re-enumerates after the FEL trigger:
 *   Boot ROM state: OUT=0x02, IN=0x81
 *   FEL mode:       OUT=0x01, IN=0x82
 *
 * Returns 0 on success, -1 on failure.
 */
static int open_device(const char *path, HANDLE *file_handle, WINUSB_INTERFACE_HANDLE *winusb_handle)
{
    *file_handle = CreateFileA(path,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED, NULL);

    if (*file_handle == INVALID_HANDLE_VALUE)
        return -1;

    if (!WinUsb_Initialize(*file_handle, winusb_handle)) {
        CloseHandle(*file_handle);
        *file_handle = INVALID_HANDLE_VALUE;
        return -1;
    }

    /*
     * Discover bulk endpoints from the USB interface descriptor.
     * We iterate over all endpoints and identify the bulk IN and OUT pipes
     * by checking the direction bit (bit 7: 1=IN, 0=OUT).
     */
    USB_INTERFACE_DESCRIPTOR iface_desc;
    if (!WinUsb_QueryInterfaceSettings(*winusb_handle, 0, &iface_desc)) {
        WinUsb_Free(*winusb_handle);
        CloseHandle(*file_handle);
        *file_handle = INVALID_HANDLE_VALUE;
        return -1;
    }

    ep_out = 0;
    ep_in = 0;
    for (UCHAR i = 0; i < iface_desc.bNumEndpoints; i++) {
        WINUSB_PIPE_INFORMATION pipe_info;
        if (!WinUsb_QueryPipe(*winusb_handle, 0, i, &pipe_info))
            continue;

        if (pipe_info.PipeType == UsbdPipeTypeBulk) {
            if (pipe_info.PipeId & 0x80)   /* Bit 7 set = IN endpoint */
                ep_in = pipe_info.PipeId;
            else                            /* Bit 7 clear = OUT endpoint */
                ep_out = pipe_info.PipeId;
        }
    }

    if (!ep_out || !ep_in) {
        printf("  Could not find bulk endpoints (OUT=0x%02X IN=0x%02X)\n", ep_out, ep_in);
        WinUsb_Free(*winusb_handle);
        CloseHandle(*file_handle);
        *file_handle = INVALID_HANDLE_VALUE;
        return -1;
    }

    printf("  Endpoints: OUT=0x%02X IN=0x%02X\n", ep_out, ep_in);

    /* Set per-pipe transfer timeouts */
    ULONG timeout = USB_TIMEOUT_MS;
    WinUsb_SetPipePolicy(*winusb_handle, ep_out,
        PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout);
    WinUsb_SetPipePolicy(*winusb_handle, ep_in,
        PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout);

    return 0;
}

static void close_device(HANDLE file_handle, WINUSB_INTERFACE_HANDLE winusb_handle)
{
    if (winusb_handle) WinUsb_Free(winusb_handle);
    if (file_handle != INVALID_HANDLE_VALUE) CloseHandle(file_handle);
}

/* Write data to the bulk OUT endpoint. Returns bytes written or -1. */
static int usb_write(WINUSB_INTERFACE_HANDLE h, const void *data, int len)
{
    ULONG transferred = 0;
    if (!WinUsb_WritePipe(h, ep_out, (PUCHAR)data, len, &transferred, NULL))
        return -1;
    return (int)transferred;
}

/* Read data from the bulk IN endpoint. Returns bytes read or -1. */
static int usb_read(WINUSB_INTERFACE_HANDLE h, void *buf, int len)
{
    ULONG transferred = 0;
    if (!WinUsb_ReadPipe(h, ep_in, (PUCHAR)buf, len, &transferred, NULL))
        return -1;
    return (int)transferred;
}


/* ═══════════════════════════════════════════════════════════════
 *  AWUC Protocol — Allwinner USB Communication
 * ═══════════════════════════════════════════════════════════════
 *
 * Reference: sunxi-tools/fel_lib.c (https://github.com/linux-sunxi/sunxi-tools)
 *
 * Every FEL command uses a 32-byte AWUC transport header followed by
 * a data payload, followed by a 13-byte AWUS status response.
 *
 * AWUC header layout (32 bytes, all little-endian):
 *   Offset  Size  Field
 *   0x00    8     Signature: "AWUC" + 4 zero bytes
 *   0x08    4     Payload data length
 *   0x0C    4     Unknown, always 0x0C000000
 *   0x10    2     Direction: 0x11=READ (device→host), 0x12=WRITE (host→device)
 *   0x12    4     Payload data length (repeated)
 *   0x16    10    Padding (zeros)
 *
 * AWUS status (13 bytes):
 *   Must start with "AWUS" (0x41 0x57 0x55 0x53). Remaining 9 bytes
 *   are not checked (content varies by firmware).
 *
 * FEL request payload (16 bytes, all little-endian):
 *   Offset  Size  Field
 *   0x00    4     Command ID (e.g., 0x001 for VERSION)
 *   0x04    4     Memory address (0 for VERSION)
 *   0x08    4     Data length (0 for VERSION)
 *   0x0C    4     Padding (zero)
 */

/* Build a 32-byte AWUC transport header. */
static void build_awuc_header(unsigned char *h, unsigned short req_type, unsigned int length)
{
    memset(h, 0, 32);
    /* Signature: "AWUC" followed by 4 zero bytes */
    h[0] = 'A'; h[1] = 'W'; h[2] = 'U'; h[3] = 'C';
    /* Payload length at offset 8, little-endian 32-bit */
    h[8]  = (unsigned char)(length);
    h[9]  = (unsigned char)(length >> 8);
    h[10] = (unsigned char)(length >> 16);
    h[11] = (unsigned char)(length >> 24);
    /* Unknown constant at offset 12: always 0x0C000000 in LE */
    h[15] = 0x0C;
    /* Request direction at offset 16, little-endian 16-bit */
    h[16] = (unsigned char)(req_type);
    h[17] = (unsigned char)(req_type >> 8);
    /* Repeated length at offset 18 */
    h[18] = h[8]; h[19] = h[9]; h[20] = h[10]; h[21] = h[11];
}

/* Build a 16-byte FEL command request. */
static void build_fel_request(unsigned char *r, unsigned int cmd,
                              unsigned int addr, unsigned int len)
{
    memset(r, 0, 16);
    /* Command ID at offset 0, little-endian 32-bit */
    r[0] = (unsigned char)(cmd);       r[1] = (unsigned char)(cmd >> 8);
    r[2] = (unsigned char)(cmd >> 16); r[3] = (unsigned char)(cmd >> 24);
    /* Memory address at offset 4 */
    r[4] = (unsigned char)(addr);      r[5] = (unsigned char)(addr >> 8);
    r[6] = (unsigned char)(addr >> 16); r[7] = (unsigned char)(addr >> 24);
    /* Data length at offset 8 */
    r[8] = (unsigned char)(len);       r[9] = (unsigned char)(len >> 8);
    r[10] = (unsigned char)(len >> 16); r[11] = (unsigned char)(len >> 24);
}

/*
 * Read and validate a 13-byte AWUS status response.
 * Returns 0 if the response starts with "AWUS", -1 otherwise.
 */
static int read_awus_status(WINUSB_INTERFACE_HANDLE h)
{
    unsigned char buf[13];
    if (usb_read(h, buf, 13) < 0) return -1;
    if (buf[0] != 'A' || buf[1] != 'W' || buf[2] != 'U' || buf[3] != 'S')
        return -1;
    return 0;
}

/* Little-endian byte-to-integer macros */
#define LE32(d, off) ((unsigned int)(d[off]) | ((unsigned int)(d[off+1]) << 8) | \
                      ((unsigned int)(d[off+2]) << 16) | ((unsigned int)(d[off+3]) << 24))
#define LE16(d, off) ((unsigned short)(d[off]) | ((unsigned short)(d[off+1]) << 8))

/*
 * Query the device version via the FEL protocol (equivalent to "sunxi-fel ver").
 *
 * This performs 9 USB bulk transfers across 3 phases:
 *
 *   Phase 1 — Send the VERSION request:
 *     OUT: 32-byte AWUC header (WRITE, length=16)
 *     OUT: 16-byte FEL request (cmd=VERSION, addr=0, len=0)
 *     IN:  13-byte AWUS status
 *
 *   Phase 2 — Read the 32-byte version response:
 *     OUT: 32-byte AWUC header (READ, length=32)
 *     IN:  32-byte version data (aw_fel_version struct)
 *     IN:  13-byte AWUS status
 *
 *   Phase 3 — Read the 8-byte FEL status (content discarded):
 *     OUT: 32-byte AWUC header (READ, length=8)
 *     IN:  8-byte FEL status
 *     IN:  13-byte AWUS status
 *
 * The 32-byte version response (aw_fel_version) contains:
 *   Offset  Size  Field
 *   0x00    8     Signature, typically "AWUSBFEX"
 *   0x08    4     SoC ID (raw); actual ID = (raw >> 8) & 0xFFFF
 *   0x0C    4     Unknown (typically 1)
 *   0x10    2     Protocol version (typically 1)
 *   0x12    1     Unknown (typically 0x44)
 *   0x13    1     Unknown (typically 0x08)
 *   0x14    4     SRAM scratchpad address (e.g., 0x00007E00)
 *   0x18    8     Padding (zeros)
 */
static void verify_fel_mode(WINUSB_INTERFACE_HANDLE h)
{
    unsigned char hdr[32], req[16], ver[32], dummy[8];

    printf("Verifying FEL mode (version query)... ");
    fflush(stdout);

    /* Phase 1: send FEL VERSION request */
    build_awuc_header(hdr, AW_USB_WRITE, 16);
    if (usb_write(h, hdr, 32) < 0) goto fail;

    build_fel_request(req, AW_FEL_VERSION, 0, 0);
    if (usb_write(h, req, 16) < 0) goto fail;

    if (read_awus_status(h) < 0) goto fail;

    /* Phase 2: read 32-byte version response */
    build_awuc_header(hdr, AW_USB_READ, 32);
    if (usb_write(h, hdr, 32) < 0) goto fail;

    if (usb_read(h, ver, 32) < 0) goto fail;
    if (read_awus_status(h) < 0) goto fail;

    /* Phase 3: read 8-byte FEL status (content is discarded) */
    build_awuc_header(hdr, AW_USB_READ, 8);
    if (usb_write(h, hdr, 32) < 0) goto fail;

    if (usb_read(h, dummy, 8) < 0) goto fail;
    if (read_awus_status(h) < 0) goto fail;

    /* Parse and display the version response */
    {
        char sig[9];
        memcpy(sig, ver, 8);
        sig[8] = '\0';

        unsigned int soc_raw = LE32(ver, 8);
        unsigned int soc_id  = (soc_raw >> 8) & 0xFFFF;   /* Extract 16-bit SoC ID */
        unsigned int unk0a   = LE32(ver, 12);
        unsigned short proto = LE16(ver, 16);
        unsigned char unk12  = ver[18];
        unsigned char unk13  = ver[19];
        unsigned int scratch = LE32(ver, 20);
        unsigned int pad0    = LE32(ver, 24);
        unsigned int pad1    = LE32(ver, 28);

        printf("OK\n\n");
        printf("FEL mode confirmed! Device version info:\n");
        printf("  %s soc=%08x(%04x) %08x ver=%04x %02x %02x "
               "scratchpad=%08x %08x %08x\n",
               sig, soc_raw, soc_id, unk0a, proto, unk12, unk13,
               scratch, pad0, pad1);
    }
    return;

fail:
    printf("FAILED\n");
    printf("  Could not verify (error %lu).\n", GetLastError());
    printf("  The FEL trigger was sent -- try 'sunxi-fel ver' to confirm.\n");
}


/* ═══════════════════════════════════════════════════════════════
 *  Main — orchestrates all steps
 * ═══════════════════════════════════════════════════════════════ */

static const char *spinner_frames[] = { "|", "/", "-", "\\" };

int main(void)
{
    printf("+==========================================+\n");
    printf("|   PCE Mini FEL Tool - All-in-One         |\n");
    printf("|   PC Engine Mini / TurboGrafx-16 Mini    |\n");
    printf("+==========================================+\n\n");

    /* ── Step 1: Check and fix USB selective suspend ────────── */
    check_usb_suspend();

    /* ── Step 2: Check and install WinUSB driver ───────────── */
    install_driver();

    /* ── Step 3: Poll for the FEL device ───────────────────── */
    printf("=== FEL Device Detection ===\n\n");
    printf("Waiting for Allwinner FEL device (VID=%04X PID=%04X)...\n",
           TARGET_VID, TARGET_PID);
    printf("Power on the PC Engine Mini now.\n");
    printf("Press Ctrl+C to cancel.\n\n");

    char *device_path = NULL;
    int spin = 0;
    while (1) {
        device_path = find_device_path();
        if (device_path) {
            printf("\r%60s\r", "");
            printf("Device detected!\n\n");
            break;
        }
        printf("\r  Polling... %s  ", spinner_frames[spin % 4]);
        fflush(stdout);
        spin++;
        Sleep(POLL_INTERVAL_MS);
    }

    /* Open the device via WinUSB */
    HANDLE file_handle = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb_handle = NULL;

    if (open_device(device_path, &file_handle, &winusb_handle) != 0) {
        printf("Failed to open device (error %lu).\n", GetLastError());
        printf("Make sure the WinUSB driver is installed.\n");
        free(device_path);
        goto done;
    }
    free(device_path);

    /* ── Step 4: Send the FEL trigger packet ───────────────── */
    printf("Sending FEL trigger packet... ");
    fflush(stdout);
    int written = usb_write(winusb_handle, FEL_PACKET, sizeof(FEL_PACKET));
    if (written != sizeof(FEL_PACKET)) {
        printf("FAILED (wrote %d/%d, error %lu)\n",
               written, (int)sizeof(FEL_PACKET), GetLastError());
    } else {
        printf("OK\n");
        printf("  Sent %d bytes to endpoint 0x%02X\n\n", written, ep_out);
    }

    /*
     * Close the USB connection before verifying.
     *
     * After receiving the FEL trigger, the Allwinner boot ROM re-enumerates
     * the USB device with different endpoint addresses (OUT changes from
     * 0x02 to 0x01, IN changes from 0x81 to 0x82). The old WinUSB handle
     * becomes invalid, so we must close it, wait for the device to settle,
     * re-detect it, and open a fresh connection.
     */
    close_device(file_handle, winusb_handle);
    file_handle = INVALID_HANDLE_VALUE;
    winusb_handle = NULL;

    /* ── Step 5: Verify FEL mode via version query ─────────── */
    printf("Waiting for device to settle...\n");
    Sleep(2000);

    /* Re-detect the device (it re-enumerates after trigger) */
    device_path = NULL;
    spin = 0;
    while (1) {
        device_path = find_device_path();
        if (device_path) break;
        if (spin > 40) { /* 10 second timeout */
            printf("\nDevice did not reappear. Try 'sunxi-fel ver' to confirm.\n");
            goto done;
        }
        printf("\r  Waiting... %s  ", spinner_frames[spin % 4]);
        fflush(stdout);
        spin++;
        Sleep(POLL_INTERVAL_MS);
    }
    printf("\r%60s\r", "");

    /* Re-open with fresh WinUSB handle (new endpoints will be discovered) */
    if (open_device(device_path, &file_handle, &winusb_handle) != 0) {
        printf("Failed to re-open device (error %lu).\n", GetLastError());
        printf("Try 'sunxi-fel ver' to confirm FEL mode.\n");
        free(device_path);
        goto done;
    }
    free(device_path);

    /* Query the FEL version to confirm the device is in FEL mode */
    verify_fel_mode(winusb_handle);
    close_device(file_handle, winusb_handle);

done:
    printf("\nPress any key to exit...\n");
    fflush(stdout);
    system("pause >nul 2>&1");
    return 0;
}
