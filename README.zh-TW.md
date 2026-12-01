# rpi-windows-arm64-drivers

[English](README.md)

給 **Raspberry Pi** 板子用的開源 **Windows 11 ARM64 驅動**合集（以及這些驅動
需要的韌體修補）。每個驅動放在 [`drivers/`](drivers/) 底下自己的目錄，各自有
README、編譯腳本、INF 檔和授權。

> **非官方專案。** 這是社群專案，不是 Raspberry Pi 或 Microsoft 的官方軟體，
> 與 Raspberry Pi Ltd、Microsoft、Broadcom、Infineon/Cypress 都沒有關係，也未經
> 其認可。這裡的東西全是實驗性、只有測試簽章的核心程式碼，請只裝在壞了也能重灌
> 的機器上。

## 支援的板子

| 板子 | SoC | 狀態 |
|---|---|---|
| Compute Module 5（Lite）＋ CM5 IO Board | BCM2712 D0 | **主要目標**；Wi-Fi 驅動在這上面實測通過 |
| Raspberry Pi 5 | BCM2712 | 主要目標；SoC 與程式路徑都跟 CM5 相同，但 Wi-Fi 驅動還沒在上面測過 |
| Raspberry Pi 4／CM4／Pi 400 | BCM2711 | **未測**（SD host 與 UEFI 都不同） |

怎麼讓 Windows 11 ARM64 在板子上開機不在本專案範圍內；本存放庫假設你已經有可用的
[rpi5-uefi](https://github.com/damian5466/rpi5-uefi) 環境，在那之上補驅動。

## 驅動一覽

| 功能 | 目錄 | 狀態 | 授權 |
|---|---|---|---|
| Wi-Fi：CYW43455（SDIO，NDIS 6.30 Native 802.11 miniport） | [`drivers/wifi-cyw43455`](drivers/wifi-cyw43455/README.zh-TW.md) | **CM5 上可用**：2.4／5 GHz WPA2-PSK、DHCP、2.4 GHz 約 30／15 Mbps；WPA3、睡眠喚醒未測 | GPL-3.0-or-later |
| USB 2.0 主機：Synopsys DWC2（UCX client，接 CM5/CM4 的 USB 2.0 OTG 腳位） | [`drivers/usb-dwc2`](drivers/usb-dwc2/README.zh-TW.md) | **只有骨架**：可編譯，從未在實機載入；尚不能傳輸（[設計](drivers/usb-dwc2/docs/DESIGN.md)） | MIT（另含 BSD-2-Clause 檔案） |
| 藍牙：CYW43455 UART HCI | - | 規劃中 | - |
| 顯示：RP1 DPI | - | 已有 UEFI GOP 修補，但尚未在實機上測試；還沒放進本存放庫 | - |
| 觸控：Goodix GT911（經 VHF 呈現為 HID 觸控螢幕） | [`drivers/touch-gt911`](drivers/touch-gt911/README.zh-TW.md) | **CM5（TypixDeck 載板）上可用**：以 RP1 GPIO10/11 模擬 I2C 讀到晶片，Windows 出現 5 點觸控螢幕；實際點擊準確度、多點、ACPI／SPB 模式**未測** | MIT |
| 板載 SD／eMMC | - | 尚未開始，歡迎社群參與 | - |
| GPU（V3D） | - | 尚未開始，歡迎社群參與 | - |
| NVMe SSD（M.2／PCIe）開機 | - | **目前不行**：CM5 從 NVMe 開 Windows 會藍屏（0x7B／0xED），換上社群修補版 `stornvme` 也一樣；目前只有 TF 卡開機驗證過。徵求協助 | - |

只有已經存在的驅動才有目錄。規劃與徵求協助的項目見
[docs/ROADMAP.md](docs/ROADMAP.md)。

## 目錄結構

```
drivers/<類別>-<晶片>/    一個目錄一個驅動：README、src/、inf/、build.ps1、授權
uefi/                     各驅動共用的韌體（rpi5-uefi／edk2-platforms）修補
tools/                    共用工具：測試憑證、GPIO／腳位多工傾印
docs/                     編譯與安裝指南、參與貢獻、路線圖、新增驅動
```

## 快速開始

1. **韌體。** 用 [`uefi/`](uefi/README.md) 裡的修補編譯並啟動 rpi5-uefi
   （BCM2712 D0 上的 Wi-Fi 晶片需要它）。
2. **編譯機。** 安裝 Visual Studio 2022 ARM64 C++ 工具與 WDK 10.0.26100
   （[docs/BUILD.md](docs/BUILD.md)），然後執行該驅動的 `build.ps1`，例如：

   ```bat
   powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\build.ps1 -Output C:\build\wifi-cyw43455
   ```

3. **目標機。** 開啟測試簽章並建立測試憑證（[docs/INSTALL.md](docs/INSTALL.md)）：

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
   ```

4. 依各驅動 README 的說明安裝，例如
   [drivers/wifi-cyw43455](drivers/wifi-cyw43455/README.zh-TW.md#快速開始)。

## 授權

整個存放庫預設採用 **MIT** 授權（[LICENSE](LICENSE)）；帶有自己授權檔的子目錄，
以該授權檔為準：

* [`drivers/wifi-cyw43455/`](drivers/wifi-cyw43455/README.zh-TW.md)：
  GPL-3.0-or-later，因為它衍生自 GPL 程式碼；`fw/` 裡的韌體檔沿用各原廠的再散布條款。
* [`uefi/`](uefi/README.md)：BSD-2-Clause-Patent（[uefi/LICENSE](uefi/LICENSE)），
  與 edk2 相同。

`tools/` 裡的共用工具和文件都是 MIT。從零寫起的新驅動預設用 MIT。詳見
[LICENSE-POLICY.md](LICENSE-POLICY.md)。

## 參與貢獻

沒人試過的板子的測試回報，跟程式碼一樣受歡迎。請看
[docs/CONTRIBUTING.md](docs/CONTRIBUTING.md)；想新增驅動的話請看
[docs/ADDING_A_DRIVER.md](docs/ADDING_A_DRIVER.md)。

## 致謝

* [damian5466/rpi5-uefi](https://github.com/damian5466/rpi5-uefi)：本專案所依賴的
  UEFI 韌體。
* [CalamityNT/Calamity](https://github.com/CalamityNT/Calamity)（ReactOS 分支，
  作者 Ahmed ARIF）：CYW43455 驅動程式碼的來源。
* Linux `brcmfmac`（ISC 授權部分）與 Raspberry Pi Linux 核心：行為參考。

商標：Raspberry Pi 是 Raspberry Pi Ltd 的商標；Microsoft 與 Windows 是 Microsoft
Corporation 的商標；其他名稱屬於各自的擁有者。本專案僅以描述用途提及。
