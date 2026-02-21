# PCE Mini FEL Tool

A single, tiny Windows executable (~50 KB) that puts your **PC Engine Mini** (or **TurboGrafx-16 Mini**) into **FEL mode** — a low-level service mode used for firmware backup, modification, and recovery.

No dependencies, no installer, no runtime needed. Just one `.exe`.

## What is FEL mode?

The PC Engine Mini uses an Allwinner R16 processor. Like all Allwinner chips, it has a built-in "FEL" mode in its boot ROM — a USB-based recovery/development interface. When in FEL mode, you can read and write the device's memory, which is the first step for any firmware modification.

The problem is that the device only briefly shows itself on USB during power-on (about 1 second), and Windows often misses it due to USB power management and missing drivers. This tool solves all of that automatically.

## What does this tool do?

When you run it, the tool performs 5 steps in order:

### 1. Disables USB Selective Suspend
Windows has a power-saving feature that puts USB ports to sleep. This adds latency that can cause Windows to miss the brief FEL device appearance. The tool checks if this is enabled and offers to turn it off.

### 2. Installs the WinUSB Driver
Windows needs a driver to talk to raw USB devices. The tool checks if the correct driver is already installed, and if not, generates and installs one automatically (similar to what the Zadig tool does, but without the manual steps).

### 3. Detects the Device
The tool polls for the FEL device (USB VID `1F3A` / PID `EFE8`) with a spinner animation. This is when you power on your PC Engine Mini.

### 4. Sends the FEL Trigger
Once detected, the tool sends a special 31-byte USB packet that tells the boot ROM to stay in FEL mode instead of booting normally.

### 5. Verifies FEL Mode
The device re-enumerates on USB after the trigger. The tool reconnects and queries the device version info (equivalent to `sunxi-fel ver`) to confirm everything worked.

## How to use

1. **Download** `pce-fel-tool.exe` from the [Releases](../../releases) page
2. **Right-click** the exe and select **Run as Administrator** (needed for driver install and power settings)
3. **Follow the prompts** — the tool will fix USB settings and install the driver if needed
4. When you see "Power on the PC Engine Mini now", **plug in your PC Engine Mini via USB and turn it on**
5. The tool will detect the device, send the trigger, and confirm FEL mode

### Example output

```
+==========================================+
|   PCE Mini FEL Tool - All-in-One         |
|   PC Engine Mini / TurboGrafx-16 Mini    |
+==========================================+

=== USB Selective Suspend Check ===

USB selective suspend is already DISABLED. Good.

=== WinUSB Driver Check ===

WinUSB driver for USB\VID_1F3A&PID_EFE8 is already installed. Good.

=== FEL Device Detection ===

Waiting for Allwinner FEL device (VID=1F3A PID=EFE8)...
Power on the PC Engine Mini now.
Press Ctrl+C to cancel.

Device detected!

  Endpoints: OUT=0x02 IN=0x81
Sending FEL trigger packet... OK
  Sent 31 bytes to endpoint 0x02

Waiting for device to settle...
  Endpoints: OUT=0x01 IN=0x82
Verifying FEL mode (version query)... OK

FEL mode confirmed! Device version info:
  AWUSBFEX soc=00166700(1667) 00000001 ver=0001 44 08 scratchpad=00007e00 00000000 00000000
```

### After FEL mode is active

Once the tool confirms FEL mode, the device stays in that state until you unplug it. You can then use standard Allwinner tools like [sunxi-fel](https://github.com/linux-sunxi/sunxi-tools) to interact with the device (read/write memory, execute code, etc.).

## Requirements

- **Windows 10 or 11** (64-bit)
- **Administrator privileges** (for driver install and USB power settings — only needed on first run)
- A **USB cable** connected between your PC and the PC Engine Mini

## Building from source

Cross-compile from WSL2 (Ubuntu) using MinGW:

```bash
# Install MinGW if not already installed
sudo apt install gcc-mingw-w64-x86-64

# Build
x86_64-w64-mingw32-gcc -O2 -s -o pce-fel-tool.exe pce-fel-tool.c \
    -lsetupapi -lwinusb -lole32
```

The resulting `pce-fel-tool.exe` is a standalone Windows executable with no external dependencies. It links against Windows system DLLs only (setupapi.dll, winusb.dll, kernel32.dll).

## Technical details

- **Language:** C (single source file)
- **SoC:** Allwinner R16 (A33 family), SoC ID `0x1667`
- **USB IDs:** VID `0x1F3A` (Allwinner) / PID `0xEFE8` (FEL device)
- **FEL trigger:** 31-byte SCSI CBW (Command Block Wrapper)
- **Version query:** Allwinner AWUC protocol (9 USB bulk transfers)
- **Device re-enumeration:** After the FEL trigger, the device changes its USB endpoint addresses (OUT: 0x02 → 0x01, IN: 0x81 → 0x82), so the tool discovers endpoints dynamically

## Credits

- FEL protocol reference: [sunxi-tools](https://github.com/linux-sunxi/sunxi-tools) by the linux-sunxi community
- Inspired by [fel4pce](https://github.com/ArcadeHustle/fel4pce)

## License

This project is provided as-is for educational and personal use.
