# usb-dwc2：DWC2 USB 2.0 主機控制器驅動（UCX client）

[English](README.md)

授權：**MIT**（[LICENSE](LICENSE)）；`src/dwc2_regs.h` 為 BSD-2-Clause
（衍生自 FreeBSD）。細節見 [NOTICE.md](NOTICE.md)。

給 Raspberry Pi SoC 內建 Synopsys DesignWare HS OTG 核心（「DWC2」）用的
Windows 11 ARM64 驅動，以 **USB 2.0 主機**身分接上微軟的 USB 堆疊
（KMDF + UCX，內建的 hub 與各類別驅動可以直接疊在上面）。

> **目前只是骨架，不能用，從來沒有在實機上載入過。**
> 它可以零警告編譯、辨識核心、強制主機模式，並把 root port 回報給 Windows；
> 但還不能傳任何 USB 資料，插上的裝置都會顯示「裝置描述元要求失敗」。
> 從這裡到「hub 後面的鍵盤能用」的計畫在 [docs/DESIGN.md](docs/DESIGN.md)，
> 需要好幾週。

## 狀態

測試系統：尚無。以 WDK 10.0.26100、KMDF 1.33、UCX 1.4 stub 編譯。

| 功能 | 狀態 |
|---|---|
| 編譯（ARM64、`/W4 /WX`、`-Analyze` 無警告） | **可用**（僅編譯） |
| 載入、資源解析（MMIO + 中斷） | **未測** |
| 核心重置、讀 `GSNPSID`/`GHWCFG1-4`、強制主機模式 | **未測** |
| Root hub（1 個 port，狀態取自 `HPRT`，供電、重置、啟用） | **未測** |
| 插拔中斷通知 hub 驅動 | **未測** |
| 登錄檔診斷鏡像、開機迴圈保護 | **未測** |
| Control / bulk / interrupt 傳輸 | **缺**（M2、M3） |
| Split transaction（HS hub 後面的 FS/LS 裝置） | **缺**（M4） |
| Isochronous | **缺**（M6） |
| 暫停/恢復、D3、控制器重置 | **缺**（M5） |

## 硬體 ID

| ID | 平台 | 狀態 |
|---|---|---|
| `ACPI\RPI101A` | BCM2712：CM5 / Pi 5 搭配 damian5466/rpi5-uefi（`Bcm2712Peripherals.asi` 的 `Device (USB0)`） | **未測** |
| `ACPI\BCM2848` | BCM2711（Pi 4 / CM4）與 BCM2837（Pi 3），edk2 Raspberry Pi UEFI | **未測** |
| `ACPI\DWC_OTG` | Pi 3 UEFI 的 `_CID`（只有 `RPI_MODEL == 3`） | **未測** |

## 需求

* **CM5 / Pi 5：** UEFI 必須在開進 Windows 前打開 VideoCore 的「USB」電源域
  （mailbox `SetPowerState`，device id 3）。目前的 rpi5-uefi 沒有做；建議的改法在
  [docs/DESIGN.md](docs/DESIGN.md#38-platform-glue)。沒有這一步，驅動多半會讀到
  亂值（然後拒絕啟動核心），也可能讓匯流排卡死，見下方「安全機制」。
* 目標機要開測試簽章（見 [../../docs/INSTALL.md](../../docs/INSTALL.md)）。

## 編譯

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\usb-dwc2\build.ps1 -Output C:\build\usb-dwc2
```

選項：`-Configuration Debug`、`-Analyze`、`-UcxVersion 1.4`、
`-CertificateThumbprint <sha1>`。輸出在 `C:\build\usb-dwc2\dwc2hcd\`
（`dwc2hcd.sys`、`.inf`、`.cat`、`.pdb`）。

## 安裝（只供 M1 實機點亮）

```powershell
# 可選的第一步：讓裝置啟動但完全不碰暫存器
pnputil /enum-devices /deviceid "ACPI\RPI101A" /drivers
reg add HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters /v DisableHardwareAccess /t REG_DWORD /d 1 /f
pnputil /add-driver dwc2hcd.inf /install
reg query HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters
# 確認沒問題後允許存取暫存器並重啟裝置（instance ID 取自第一行指令的輸出）
reg add HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters /v DisableHardwareAccess /t REG_DWORD /d 0 /f
pnputil /restart-device "<instance ID>"
```

## 診斷

全部數值都在 `HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters`
（清單見 [src/diag.c](src/diag.c)）。重點：`DiagStage`（9 = 核心已在主機模式且中斷已開，
10 = port 上有東西接著）、`DiagFailStage`／`DiagStatus`、`DiagSnpsId`（應為
`0x4F54xxxx`）、`DiagHwCfg1..4`、`DiagHprt`、`DiagIsrCount`、`DiagUsbDeviceAddCalls`。

## 安全機制

* `DisableHardwareAccess = 1`：裝置會啟動，但絕不碰 MMIO。
* 開機迴圈保護：第一次存取暫存器前把 `HwAttempt` 設為 1 並寫回磁碟，結束後清掉。
  如果中間當機，下次啟動看到 `HwAttempt = 1` 就跳過硬體（`DiagFailStage = 0x80`）。
  刪掉 `HwAttempt` 才會再試。

## 已知限制

狀態表中標為「缺」的都還沒做。只有一個 root port；root port 的暫停/恢復會被拒絕。
高速模式下 frame number 每 2048 frame 會繞回。
