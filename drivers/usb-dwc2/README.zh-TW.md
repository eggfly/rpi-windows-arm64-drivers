# usb-dwc2：DWC2 USB 2.0 主機控制器驅動（UCX client）

[English](README.md)

授權：**MIT**（[LICENSE](LICENSE)）；`src/dwc2_regs.h`、`src/hcd.c`、`src/iso.c`
為 BSD-2-Clause（衍生自 FreeBSD `dwc_otg`）；`pi5mailbox-power/pi5-mailbox-power-control.patch`
為 BSD-2-Clause-Patent（被修補專案的授權）。細節見 [NOTICE.md](NOTICE.md)。

給 Raspberry Pi SoC 內建 Synopsys DesignWare HS OTG 核心（「DWC2」）用的
Windows 11 ARM64 驅動，以 **USB 2.0 主機**身分接上微軟的 USB 堆疊
（KMDF + UCX，內建的 hub 與各類別驅動可以直接疊在上面）。

> **實驗性質。2026-12-01 第一次在實機成功（0.6，CM5 TypixDeck 載板）：**
> root port 強制全速時，FE2.1 hub、內建 QMK 鍵盤（HID 鍵盤＋consumer/system control）、
> ESP32-S3 複合裝置（UAC＋CDC 序列埠）和一個 USB 接收器（HID 滑鼠）都在 Windows 裡列舉並啟動，
> 傳輸錯誤為 0。0.7 起全速 isochronous 串流在封包層級可用（ESP32-S3 UAC2 喇叭＋feedback，封包錯誤 0）。
> 鍵盤和滑鼠輸入已有人在機器旁實際確認可用（0.8）。**尚未有人確認**：喇叭是否真的出聲。
> 0.1 骨架版在 CM5 上一載入就藍屏，之後每次開機都藍屏；0.4 起有**開機閘門**：
> 除非這次開機用 `tools/arm.ps1` 明確啟用（揮發性登錄機碼，重開機就消失），否則驅動一律拒絕這個裝置（問題碼 31），
> 出問題的版本不會再讓機器陷入開機迴圈。安裝前請先讀英文版的「Boot gate」「Recovery」。

## 狀態

測試系統：CM5＋TypixDeck 載板、Windows 11 26100、韌體不開 USB 電源域、Pi5Mailbox 0.1.0.17
（含電源擴充）、`PowerOnViaMailbox=1`、`MailboxIgnoreState=1`、`ForceFullSpeed=1`。
以 WDK 10.0.26100、KMDF 1.33、UCX 1.4 stub 編譯。證據見 [docs/BRINGUP_RESULTS.md](docs/BRINGUP_RESULTS.md)。

| 功能 | 狀態 |
|---|---|
| 編譯（ARM64、`/W4 /WX`、`-Analyze` 無警告） | **可用**（僅編譯） |
| 開機閘門拒絕裝置時的載入 | **可用**（CM5） |
| 載入、資源解析（MMIO + 中斷） | 0.4 起**可用**（0.1 會當機） |
| 核心重置、讀 `GSNPSID`（0x4F54280A）／`GHWCFG1-4`、強制主機模式、FIFO 配置 | **可用**（CM5） |
| Root hub（1 個 port，狀態取自 `HPRT`，供電、重置、啟用） | **可用**（CM5） |
| Host channel、slave mode（PIO）引擎，移植自 FreeBSD（M2） | 全速下**可用**（CM5） |
| Control 傳輸、驅動自己做 SET_ADDRESS、EP0 max packet 更新 | **可用**（CM5，4 個裝置） |
| Interrupt 傳輸（HID） | Windows 啟動了 HID 堆疊；**實際按鍵事件未確認** |
| Bulk 傳輸（CDC） | **可用**（CM5：開 DTR 後讀到 ESP32 的統計） |
| 全速 root port 策略（`ForceFullSpeed`，預設 1）：HS hub 以 FS 運作、不用 split | **可用**（CM5） |
| Split transaction（HS hub 後面的 FS/LS 裝置，M4，只在 `ForceFullSpeed = 0`） | **未測** |
| 經 Pi5Mailbox 打開 USB 電源域（`PowerOnViaMailbox = 1`，需要 `pi5mailbox-power/`） | 搭配 `MailboxIgnoreState = 1` **可用**；BCM2712 的 GET_POWER_STATE(3) 一直回 0 |
| URB 取消、endpoint abort/purge/reset、URB 逾時 | **未測** |
| Isochronous：全速裝置、不經 split（M6a，`src/iso.c`，[ISO_INTEGRATION.md](ISO_INTEGRATION.md)） | 封包層級**可用**（CM5：48 kHz 立體聲 OUT＋feedback IN，封包錯誤 0）；**是否出聲未確認** |
| Isochronous：高速裝置、TT 後面的 FS split（M6b） | **缺**（URB 拒收） |
| 暫停/恢復、D3、控制器重置、CLEAR_TT_BUFFER | **缺**（M5） |

## 硬體 ID

| ID | 平台 | 狀態 |
|---|---|---|
| `ACPI\RPI101A` | BCM2712：CM5 / Pi 5 搭配 damian5466/rpi5-uefi（`Bcm2712Peripherals.asi` 的 `Device (USB0)`） | **可用**（CM5）；Pi 5 未測 |
| `ACPI\BCM2848` | BCM2711（Pi 4 / CM4）與 BCM2837（Pi 3），edk2 Raspberry Pi UEFI | **未測** |
| `ACPI\DWC_OTG` | Pi 3 UEFI 的 `_CID`（只有 `RPI_MODEL == 3`） | **未測** |

## 需求

* **CM5 / Pi 5：** 驅動碰核心前，VideoCore 的「USB」電源域（mailbox `SetPowerState`，device id 3）
  必須是開的；原版 rpi5-uefi 不會開。兩種做法：[pi5mailbox-power/](pi5mailbox-power/) 的 Pi5Mailbox 擴充
  搭配 `PowerOnViaMailbox = 1`（上面結果用的就是這條），或韌體修補
  [`uefi/edk2-platforms-bcm2712-usb-hcd-power.patch`](../../uefi/README.md)（已編譯，未上機測）。
  兩者都沒有的話，驅動多半會讀到亂值（然後拒絕啟動核心），也可能讓匯流排卡死。
* 目標機要開測試簽章（見 [../../docs/INSTALL.md](../../docs/INSTALL.md)）。

## 編譯

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\usb-dwc2\build.ps1 -Output C:\build\usb-dwc2
```

選項：`-Configuration Debug`、`-Analyze`、`-UcxVersion 1.4`、
`-CertificateThumbprint <sha1>`。輸出在 `C:\build\usb-dwc2\dwc2hcd\`
（`dwc2hcd.sys`、`.inf`、`.cat`、`.pdb`）。

## 安裝、上機與救援

安裝流程（`tools/install.ps1` → `tools/arm.ps1` → `tools/status.ps1`）、開機閘門、安全開關
（`DisableHardwareAccess`、`HwAttempt`、`BootAttempts`）、速度策略、診斷值與救援方式，
以英文版 [README.md](README.md) 的「Boot gate」「Safety switches」「Install and bring-up」
「Recovery」「Diagnostics」各節為準。

## 已知限制

狀態表中標為「缺」或「未測」的都是。只有 slave mode：每個封包都由 CPU 搬、各花一次中斷
（吞吐量未量）。Interrupt endpoint 最多每 10 ms 輪詢一次。每個 endpoint 同時只有一個 URB。
root port 的暫停/恢復會被拒絕。
