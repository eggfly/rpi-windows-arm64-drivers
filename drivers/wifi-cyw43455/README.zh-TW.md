# wifi-cyw43455：CYW43455 SDIO Wi-Fi 驅動（Windows 11 ARM64）

[English](README.md) · [回到驅動合集](../../README.zh-TW.md)

Raspberry Pi 系列板載 Wi-Fi（Infineon/Cypress **CYW43455**，SDIO 介面）在
**Windows 11 ARM64** 上的開源 **NDIS 6.30 Native 802.11（ExtSTA）miniport**
驅動，透過 Microsoft 內建的 SD 匯流排驅動（`sdbus.sys`）運作。掃描、設定檔與
WPA2 交握都由 Windows 自己的 WLAN 服務（`wlansvc`）處理，所以這張網卡在
Windows 裡的用法跟一般 Wi-Fi 網卡一樣。

> **非官方驅動。** 本驅動與 Raspberry Pi Ltd、Infineon/Cypress、Broadcom、
> Microsoft 都沒有關係，也未經其認可。這是實驗性、只有測試簽章的核心程式碼，
> 請只裝在壞了也能重灌的機器上。

**本目錄授權：GPL-3.0-or-later**（見[授權與致謝](#授權與致謝)）。

以下路徑除了以 `../../`（存放庫根目錄）開頭的以外，都是相對於本目錄
（`drivers/wifi-cyw43455/`）。

## 狀態

版本 **1.0.3.8**，2026-11-30 在 **Compute Module 5 Lite（BCM2712 D0）＋ 官方
CM5 IO Board**、Windows 11 ARM64 build **26200** 上實測：

| | |
|---|---|
| 韌體 7.45.229 下載、CLM、NVRAM | 正常 |
| 掃描（Windows 介面／`netsh wlan`） | 正常 |
| **WPA2-PSK／AES，2.4 GHz**（四向交握由 Windows 的 wlansvc 完成） | **正常** |
| DHCP、一般 IP 通訊 | 正常 |
| 傳輸速度（區網、2.4 GHz、連線速率 72 Mbps） | 下載約 30 Mbps／上傳約 15 Mbps |
| 穩定度 | 傳輸 86 MB，錯誤 0、丟棄 0、SDIO 錯誤 0 |
| **WPA2-PSK／AES，5 GHz**（2 台 AP，連線速率 433 Mbps） | **正常**；傳輸速度未測 |
| 手動在已儲存的網路間切換（2.4 GHz ↔ 5 GHz） | 正常 |
| WPA3、開機自動連線、睡眠喚醒 | 尚未測試 |
| Raspberry Pi 5、Pi 4／CM4、Pi 3B+ | 尚未測試 |
| 藍牙 | 不屬於本驅動（Pi 的藍牙走 UART；規劃為另一個驅動） |

完整支援表見 [../../docs/ROADMAP.md](../../docs/ROADMAP.md)。

## 需求

* **BCM2712** 板子（CM5／Raspberry Pi 5）跑 Windows 11 ARM64，並使用依
  [`../../uefi/`](../../uefi/README.md) 修補過的 [rpi5-uefi](https://github.com/damian5466/rpi5-uefi)。
  沒有這個修補，D0 晶片上的 Wi-Fi 根本不會被列舉（SDIO2 腳位功能號錯誤、SDIO2
  host 沒有設定）。
* 開啟**測試簽章**（`bcdedit /set testsigning on`，Secure Boot 要關），並建立
  測試憑證（[`../../tools/new_test_cert.ps1`](../../tools/new_test_cert.ps1)）。目前沒有正式簽章版。
* 編譯：Visual Studio 2022（含 ARM64 C++ 工具）＋ **WDK 10.0.26100**
  （見 [../../docs/BUILD.md](../../docs/BUILD.md)，本驅動專屬細節見
  [docs/BUILD.md](docs/BUILD.md)）。

## 快速開始

在編譯機上，於存放庫根目錄執行：

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\build.ps1 -Output C:\build\wifi-cyw43455
```

在目標機上（系統管理員），用修補過的 UEFI 開機、測試簽章已開，一樣在存放庫根目錄：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\tools\install.ps1 -Dir C:\build\wifi-cyw43455
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\tools\read_diag.ps1
```

這會在 **SDIO function 1 裝 `cyw43455.inf`**、在 **function 3 裝 null driver
`cyw43455null.inf`**，function 2 不裝任何東西。接著從工作列連線，或
`netsh wlan connect name=MyAP`。
完整步驟、登錄檔設定、韌體查找順序見 [docs/INSTALL.md](docs/INSTALL.md)
（通用的測試簽章流程見 [../../docs/INSTALL.md](../../docs/INSTALL.md)）。

## 運作原理（精簡版）

* `sdbus.sys` 把晶片列成三個 PDO：`SD\VID_02D0&PID_4345&FN_1/2/3`。miniport
  **只綁 FN_1**，自己用 CMD52／CMD53 存取 F0／F1／F2（F2 用 byte 模式，每段
  ≤512 bytes）。
* **FN_2 絕對不能掛驅動**：sdbus 在 PDO 啟動時會打開 F2，然後輪詢約 96 秒等一個
  要韌體跑起來才會出現的 ready 位元；啟動失敗後 sdbus 會用 3.3 V 重新初始化整張
  卡，而 Windows 從來不切 WL_REG_ON，已經在 1.8 V 的晶片就會消失，直到下次冷開機。
  （早期掛在 FN_2 的輔助驅動 `cyw43455sdio` 因此已移除；FN_3 只掛 null driver。）
* 奇數長度的 byte 模式 CMD53 寫入會讓 sdbus 逾時；照 brcmfmac 的做法補到 4 的倍數。
* 真正的 Windows `nwifi.sys` 需要：註冊 `NDIS_MINIPORT_ADAPTER_NATIVE_802_11_ATTRIBUTES`、
  以 METHOD 形式處理 `OID_DOT11_RESET_REQUEST`、一批 ExtSTA OID、reset／掃描時
  不清空的 BSS 清單，以及立刻完成、再依序送出連線指示的 CONNECT_REQUEST。

完整版（含證據與跟 Linux brcmfmac 的逐項對照）在 **[docs/DESIGN.md](docs/DESIGN.md)**；
Linux 參考記錄在 [docs/LINUX_REFERENCE.md](docs/LINUX_REFERENCE.md)；開發過程在
[docs/DEVLOG.md](docs/DEVLOG.md)（文件為英文）。

## 已知限制

* 只在 CM5 ＋ CM5 IO Board 上測過。Pi 5 理論上走同一條路但未測；Pi 4／CM4／
  Pi 3B+ 的 SD host 不同，未測。
* 未測：WPA3、5 GHz 傳輸速度、開機自動連線、睡眠喚醒。
* 回報給 Windows 的 PHY 類型固定是 802.11n，5 GHz 也一樣（只影響顯示）。
* 每 10 ms 輪詢（F1 卡中斷從未觸發）、F2 byte 模式、主機端沒有 TX glom：
  吞吐量低於 Linux（同晶片 40–50 Mbps）。
* MAC 位址由驅動產生（穩定、本地管理位址）：晶片 OTP 裡只有 Broadcom 預設值。
  要用板子真正的 WLAN MAC，請設登錄值 `MacAddress`。
* 對運作中的 SDIO function 重新啟動／更換驅動，可能讓晶片消失到下次冷開機
  （Windows 上沒有 WL_REG_ON 重置）。
* 只有測試簽章。
* 藍牙不屬於本驅動。

## 除錯

* `tools\read_diag.ps1`：SDIO function 狀態、驅動的分階段診斷（`DiagSvcStage`
  10 … 140）與錯誤細節。
* `tools\trail.ps1`：Windows 最近送來的 64 個 OID 與回傳狀態、連線狀態機。
* `tools\wifi_diag.ps1`：從 UEFI 到 IP 的分層檢查（晶片有沒有電、SD host 有沒有
  啟動、SDIO function 有沒有列舉、有沒有綁驅動、有沒有網卡）。
* `../../tools/win_pin_dump.ps1`：GPIO28–35（WL_ON、BT_ON、SDIO2）的腳位多工狀態。
* `DbgPrintEx` 輸出，前綴 `cyw43455:`（DebugView，開 kernel capture）。
* ETW：`Microsoft-Windows-SDBus`、`Microsoft-Windows-NDIS`。
* [`linux-ref/`](linux-ref/README.md)：在同一塊板子上錄 Linux 的實際行為當標準答案。

每個階段與診斷值的意義見 [docs/DESIGN.md 第 8 節](docs/DESIGN.md#8-diagnostics)。

## 參與貢獻

非常歡迎其他板子的測試回報，以及中斷、WL_REG_ON、WPA3、WiFiCx 移植等方面
的工作。回報要附哪些資料（以及哪些要先遮掉）請看
[../../docs/CONTRIBUTING.md](../../docs/CONTRIBUTING.md)。

## 授權與致謝

* 本驅動（本目錄中 `fw/` 以外的全部內容）：**GPL-3.0-or-later**（[COPYING](COPYING)）。以
  [CalamityNT/Calamity](https://github.com/CalamityNT/Calamity)（ReactOS 分支，
  commit `29c38746bce6b544929976d10eb09592aab123df`，作者 Ahmed ARIF）的
  `cyw43455`／`cyw43455sdio` 為基底，移植到 Windows WDK，並對照 Linux
  **brcmfmac** 補齊（只取 ISC 授權的檔案；聲明見 [LICENSE.brcmfmac-ISC](LICENSE.brcmfmac-ISC)）。
* `fw/` 內的韌體：Broadcom／Cypress（Infineon）可再散布韌體，來自 linux-firmware
  與 Raspberry Pi 韌體，各依其授權（[fw/WHENCE](fw/WHENCE)）。
* 需要搭配 [`../../uefi/`](../../uefi/README.md) 裡給
  [damian5466/rpi5-uefi](https://github.com/damian5466/rpi5-uefi) 的 UEFI 修補。

詳見 [NOTICE.md](NOTICE.md)。存放庫其他部分的授權見
[../../LICENSE-POLICY.md](../../LICENSE-POLICY.md)。

**免責聲明**：本軟體依「現狀」提供，不附任何擔保（見 GPL）。核心驅動可能讓系統
當機或卡住，Wi-Fi 驅動會發射無線電訊號，使用時請自行遵守當地法規。
