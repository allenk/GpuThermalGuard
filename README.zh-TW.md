# GpuThermalGuard

[English](README.md) | 繁體中文

**以 NVML 為核心、輕量的 Windows NVIDIA GPU 溫度保護與即時監控工具 —— 現在也能直接畫進遊戲裡。**

GpuThermalGuard 持續監控 GPU telemetry；偵測到危險溫度或快速上升的熱趨勢時，會套用預先設定的較低功率限制。它以原生 C++/Win32 製作，目標是在 GPU 本身可能不穩定時，依然提供小型、快速而可靠的保護層。

> [!WARNING]
> 這是獨立開發的風險緩解工具，不是 NVIDIA 產品，也不是韌體、驅動、散熱或硬體修復方案。它無法保證攔截所有 TDR；受影響或故障的顯示卡仍可能需要官方、SKU 相符的 VBIOS 更新或 RMA。

![GTG 面板畫在 4K 的 Direct3D 12 遊戲畫面內：溫度、功率、VRAM、GPU、CPU、RAM、網路與 FPS，頂部是時鐘，FPS 卡上顯示已玩 19 分鐘](docs/images/overlay-dx12-4k.jpg)

## 1.3.17 新功能

這是 1.3.0 之後下一個公開版本。中間的版本沒有在這裡發佈，改動都收在這一版。

- **GPU 驅動被重置時會示警，並降低功率。** Windows 記錄到驅動重置（TDR）時，GTG 會跳出警示，直到你按掉為止，並把顯示卡維持在安全功率，等你手動恢復。只有驅動錯誤、沒有重置時，只示警（[驅動重置之後](#驅動重置之後)）。
- **AI agent 可以使用 GTG，範圍由你決定。** GTG 旁邊的 `gtg-mcp.exe` 是一個 MCP server。Agent 可以讀 GTG 的資料、暫時試一個功率上限，也可以把它存下來。你沒勾選之前，全部都是關的（[AI agent（MCP）](#ai-agentmcp)）。
- **從 Details 結束 process。** 某個程式占住你需要的記憶體或 GPU 時用得到（[結束 process](#結束-process)）。
- **Host View。** 對主機項目雙擊，每台配對的主機各有一頁：連線、評估、版本和所有讀值（[Host View](#host-view)）。
- **沒有 NVIDIA GPU 也看得到 GPU 和 VRAM。** AMD 和 Intel 的顯示晶片（內顯也算）由 Windows 提供讀值。只監看，沒有保護（[沒有 NVIDIA GPU 時](#沒有-nvidia-gpu-時)）。
- **OSD 背景**，從不透明到完全沒有底色（[OSD 背景](#osd-背景)）。
- **從另一台 GTG 更新。** 給不該連到 GitHub 或共用資料夾的機器用（[更新](#更新)）。
- **修正幾項讀值。** App 的 RAM 會算進它對映的檔案；網路是最近一秒的速率；FPS 讀得到 32 位元程式，也讀得到同時畫兩個視窗的程式。FPS 偏低不再算警示。
- **啟動時，顯示卡的功率上限若高於你設定的工作功率上限，GTG 會把它降下來。** 以前要等你按套用才會（[保護流程](#保護流程)）。

## 1.3.0 加入的功能

- **Direct3D 12 overlay 又掛得上了。** 某次 Windows 更新帶來的 Direct3D 12 runtime（`D3D12Core.dll` 10.0.26100.9818），`Signal` 開頭的指令太短，放不下 overlay 的 patch。從那之後，這台機器上的 Direct3D 12 遊戲全部被拒絕。現在 `Signal` 改成換掉 command queue vtable 裡的指標（[以 Splice 打造](#以-splice-打造)）。
- **Details。** 對某個項目雙擊，就能看到背後前十名的 app，以及每個 app 的 GPU、VRAM、CPU、RAM 與網路用量。再對某個 app 雙擊，就會打開它工作的資料夾（[Details](#details)）。
- **Overlay 的 log 講得更清楚。** 啟動 log 會記下是哪個遊戲、它跑在哪一版 Direct3D 12 runtime 上，也分得出遊戲是被關掉，還是真的失敗。

## 1.2 加入的功能

- **從 GitHub 更新。** GTG 每天檢查一次本 Repository 的 Release，有新版就通知你。你同意之前什麼都不會裝；同意之後，它會挑一個不影響保護的時機更新、重新啟動，新版沒有正常啟動就自動退回原本的版本。區域網路上的共用資料夾也可以取代 GitHub 當更新來源（[更新](#更新)）。
- **主機（Hosts）。** 同一個網路裡的 GTG 用一次性配對碼配對後，彼此會以第九個項目出現在對方的面板上。主機視窗也能幫它們更新，一台接一台（[主機](#主機)）。
- **高負載是哪個程式造成的。** GPU、VRAM、CPU 或 RAM 持續偏高時，OSD 會在該項目的曲線上標出造成負載的程式名稱（[高負載程式](#高負載程式)）。
- **Tiny。** 精簡 OSD 可以收成一格小小的直條圖（[Tiny](#tiny)）。
- **卡片。** 展開 OSD 可以改用卡片呈現，每張卡有完整讀值和自己的曲線（[卡片](#卡片)）。
- **Tray 圖示上的紫點**：有新版本等著安裝時出現。
- **沒有 NVIDIA GPU 時只監看，不再一直重啟。** CPU、RAM、NET、FPS、OSD、主機與更新照常運作，狀態列會說明沒有保護。1.2.6 之前，這種機器上的 GTG 每隔幾秒就出現又消失。
- **Release 有簽章。** 從 1.2.6 起，EXE 用專案自己的憑證簽章，從 GitHub 更新時只安裝它簽的檔案。這張憑證是自簽的，所以 Windows 仍顯示未知的發行者（[更新](#更新)）。

## 1.1 加入的功能

- **自帶 Direct3D 12 runtime 的遊戲，現在也掛得上 overlay。** 有些遊戲會把 Agility SDK 的 `D3D12Core.dll` 放在自己的資料夾裡。GTG 以前從 Windows 內建的 runtime 算出 overlay 要用的 Direct3D 12 進入點，偏偏那不是這些遊戲實際在跑的那一份，結果 O 閃紅色、掛不上去。現在改從遊戲真正載入的 runtime 去算（[做法](#運作方式)）。
- **附加一次，只暫停一次。** 在 Direct3D 12 上，overlay 要裝七個 hook。以前是一個一個裝，每裝一個就把遊戲的執行緒暫停一次；[Splice](https://github.com/allenk/splice) 1.2 把七個當成一次 transaction 安裝，遊戲的執行緒只暫停一次，七個要嘛一起裝上，要嘛一個都不裝。
- **附加失敗會說原因。** EXE 旁邊的 `GpuThermalGuard-overlay-startup.log` 現在會記下附加被拒絕的原因，不再只有一個錯誤碼。
- **修正：開機後第一個小時的歷史時間軸。** 電腦開機未滿 55 分鐘時，跟著即時資料走的時間軸 thumb 會停在軌道中段，拖曳也只能在一小段範圍內移動。

## 1.0 加入的功能

- **遊戲內 Overlay。** 面板直接畫在 Direct3D 11 與 Direct3D 12 遊戲的畫面裡，在獨佔全螢幕與無邊框全螢幕下也看得到，桌面視窗做不到這一點。在你按下 Overlay 熱鍵之前，不會注入任何東西。以 [Splice](https://github.com/allenk/splice) 打造。
- **Overlay 熱鍵。** 預設 `Alt`+`F10`，錄製方式參考 PowerToys，並向 Windows 檢查是否與其他程式衝突。
- **遊戲中由 overlay 取代桌面 OSD。** 勾選**遊戲中隱藏桌面 OSD**（預設勾選）時，掛著 overlay 的遊戲在前景期間，置頂的桌面 OSD 會自動讓開；離開遊戲的那一刻就回來。
- **O 按鈕。** 狀態燈旁的小圓環顯示 overlay 的狀態，作用和熱鍵一樣：靛色，按下即附加；黃色，前景遊戲已有 overlay；轉動，正在附加；短暫紅色，那個程式無法掛上 overlay。
- **整條頂部都能拖曳**，按鈕也算在內；OSD 移動時外框會微微發亮。
- **全新的 FPS 統計方式。** GTG 現在分得出遊戲畫面是經 Windows 合成，還是直接翻到螢幕上，並對兩種情況計算各自正確的數字。
- **時鐘與遊戲時間。** 滑鼠離開 OSD 時，頂部顯示目前時間；FPS 卡顯示你已經玩了多久。
- **磁吸對齊。** 拖曳 OSD 時會吸附到螢幕與工作列的邊緣。
- **淺色與深色主題**，可跟隨 Windows 或手動選擇；主視窗重新設計。

## 下載

每個版本提供兩個套件。兩者裡的程式是同樣的檔案；overlay 就是放在旁邊的那個 DLL。

| 套件 | 內容 | 適合 |
| --- | --- | --- |
| `GpuThermalGuard-<version>-windows-x64.zip` **（推薦）** | `GpuThermalGuard.exe`、`gtg_overlay.dll`、`gtg-mcp.exe` | 所有人；全螢幕遊戲中看得到面板的唯一方式 |
| `GpuThermalGuard-<version>-no-overlay-windows-x64.zip` | `GpuThermalGuard.exe`、`gtg-mcp.exe` | 確定用不到遊戲內 overlay 的機器 |

EXE 旁邊沒有 `gtg_overlay.dll` 時，Overlay 相關設定不會顯示，也不會註冊熱鍵。之後放入 DLL 並重新啟動 GTG 即可啟用。

`gtg-mcp.exe` 是給 [AI agent](#ai-agentmcp) 用的。沒有 agent 的 client 啟動它，它什麼都不做；沒有它，GTG 也照常運作。

從 1.2.5 起，每個 Release 另外附上單獨的 `gtg-update.json`、`GpuThermalGuard.exe` 與 `gtg_overlay.dll`，從 1.3.17 起再加上 `gtg-mcp.exe`。這些檔案是給 GTG 的更新功能讀的；要手動安裝請下載 ZIP。1.1.0 沒有更新功能，從 1.1.0 換到 1.2.5 需要手動裝一次。

## 畫面

| 淺色 | 深色 |
| --- | --- |
| ![淺色主題的主視窗](docs/images/main-light-zh-TW.png) | ![深色主題的主視窗](docs/images/main-dark-zh-TW.png) |

截圖中的設定屬於單一工作站，不是所有 GPU 的建議門檻。

## 遊戲內 Overlay

| Direct3D 12 | Direct3D 11 |
| --- | --- |
| <img src="docs/images/overlay-dx12.gif" alt="Direct3D 12 遊戲中的 overlay，每秒更新兩次，頂部是時鐘，FPS 卡上有遊戲時間" width="240"> | <img src="docs/images/overlay-dx11.gif" alt="Direct3D 11 遊戲中的 overlay，顯示 229 FPS 與已玩 1 分鐘" width="220"> |

桌面 OSD 是一個視窗，獨佔全螢幕的遊戲，或會一直把自己留在最上層的遊戲，就會直接把它蓋住。Overlay 則把同一個面板**畫進遊戲自己的影格裡**：由 GTG 繪製，遊戲行程裡的小 DLL 只負責在遊戲送出畫面前，上傳這張圖並畫上去。項目相同、排列相同、大小相同，位置對應桌面 OSD 在它所在螢幕上的位置。

### 運作方式

1. 主視窗的 **Overlay** 預設勾選。它只註冊熱鍵，不注入任何東西。
2. 讓遊戲在前景，按下熱鍵（或點桌面 OSD 上的 O）。GTG 會啟動一個短命的 helper（同一支 EXE），先檢查目標：必須是你這個 session 裡原生的 64 位元行程，不是系統或關鍵行程、不在 Windows 目錄底下、也不是 GTG 自己；接著**在自己的行程裡**算出 Direct3D 的進入點，完全不碰遊戲；全部通過後，才把 `gtg_overlay.dll` 載入遊戲。我們實測時，面板在一秒內就出現。

   遊戲若自帶 Direct3D 12 runtime，會多一個步驟。helper 先找出遊戲載入的那個 `D3D12Core.dll`（必須剛好一個，否則拒絕），離線確認它是 Microsoft 簽章，再**只載入 helper 自己的行程**，用遊戲實際在跑的同一個 runtime 算出進入點。遊戲自己的選擇一律不動；沒有自帶 runtime 的遊戲，走的還是原來的路。
3. 在同一個遊戲裡再按一次熱鍵隱藏 overlay，再按一次顯示。
4. 最多可以**同時有四個遊戲**掛著 overlay，各自是獨立的 session。
5. 前景程式無法掛上 overlay 時，O 會閃一下紅色。這個程式在執行期間不會再被嘗試，也不會占用四個名額之一。

DLL 會留在遊戲裡直到遊戲結束 —— 隱藏 overlay 或關閉這個功能只會停止繪製，不會從執行中的遊戲卸載程式碼。helper 行程跟著遊戲存在，遊戲結束它就結束。要替換 GTG 的檔案前，請先把遊戲關掉重開。

### O 按鈕

| 時鐘 | 按鈕 | Overlay 中 |
| --- | --- | --- |
| <img src="docs/images/compact-clock.png" alt="單欄精簡面板，頂部是綠色狀態燈、靛色的 O 與時間" width="148"> | <img src="docs/images/compact-buttons.png" alt="滑鼠移到頂部時：靛色的 O、鎖頭與箭頭" width="148"> | <img src="docs/images/compact-overlay-live.png" alt="前景遊戲已掛上 overlay 時，O 變成黃色" width="148"> |

狀態燈旁的圓環代表 overlay 的狀態，同時也是一個作用和熱鍵相同的按鈕：

- **靛色** —— 前景程式目前沒有 overlay；點一下即附加，或重新顯示。
- **黃色** —— 前景程式已經有 overlay；點一下即隱藏。遊戲內那份 overlay 上的 O 一律是黃色。
- **轉動** —— 正在附加。圓環會一邊轉一邊漸漸偏向黃色，直到 overlay 畫出來；這段期間點擊會被忽略。有些遊戲需要好幾秒。
- **短暫紅色** —— 那個程式無法掛上 overlay。熱鍵也會給同樣的回饋，所以按下去一定看得到反應。

OSD 永遠不會搶走鍵盤焦點，所以點 O 作用的對象，就是你剛才正在使用的程式 —— 和熱鍵作用的對象相同。

### 遊戲中隱藏桌面 OSD

**遊戲中隱藏桌面 OSD**（主視窗左下角，預設勾選）讓 overlay 取代桌面 OSD：掛著 overlay 的遊戲在前景期間，置頂的 OSD 會被隱藏，畫面上不會同時出現兩份，Windows 也不必在遊戲上方多合成一個視窗。

一離開遊戲 —— `Alt`+`Tab`、開始功能表、工作管理員、`Ctrl`+`Alt`+`Del`、按熱鍵，或遊戲結束 —— OSD 就會回來，而且頂部顯示的是按鈕而不是時鐘，方便你立刻移動它。回到遊戲半秒後它會再次隱藏，所以快速 `Alt`+`Tab` 不會讓它閃爍。同時有幾個遊戲掛著 overlay 時，以在前景的那一個為準。取消勾選則兩者都保留。

### Overlay 熱鍵

<img src="docs/images/overlay-hotkey.png" alt="Overlay 熱鍵對話框，以鍵帽顯示 Alt 與 F10" width="360">

直接按下你要的組合鍵，它會以鍵帽顯示並即時檢查。組合必須含 `Ctrl`、`Alt`、`Shift` 或 `Win`；`F12` 會被拒絕，因為 Windows 保留它給偵錯工具；已被其他程式占用的組合會提示，而不會被存下來。對話框開著且在前景時，你按的鍵只會送到它，所以 `Alt` 不會打開選單、`Win` 也不會打開開始功能表。

### 色彩

**Auto SDR（skip prompt）** 預設勾選：overlay 直接假設遊戲是 SDR，不另外詢問。取消勾選後，每個遊戲第一次按熱鍵時會詢問要以 SDR 解讀，還是維持嚴格模式。不支援 HDR 輸出；在 HDR 遊戲上，overlay 可能偏亮或偏淡。

### 支援與不支援

- **支援：** 原生 64 位元的 Direct3D 11 與 Direct3D 12 遊戲，視窗、無邊框或全螢幕皆可。
- **不支援：** Vulkan、OpenGL 與 Direct3D 9 遊戲（看得到的情況下，桌面 OSD 照樣能用）、32 位元遊戲、HDR。
- **不是對象：** 只重畫視窗一部分，或沒有自己視窗的程式 —— 終端機、瀏覽器、大多數桌面應用程式。Overlay 是為遊戲設計的；對這類程式，O 會轉動最多十秒，然後閃紅色。
- **Anti-cheat。** GTG 不做任何躲避 anti-cheat 的事：不隱藏模組、不 manual map、不從 loader 清單移除自己。有 anti-cheat 的遊戲可能拒絕 overlay，或把它當成作弊程式。**請不要在受保護或競技類的線上遊戲中使用 overlay。** 遊戲拒絕它，就代表那款遊戲不支援。

### 以 Splice 打造

Overlay 透過 [Splice](https://github.com/allenk/splice) hook 遊戲送出畫面的路徑。Splice 是同一位作者開發的跨平台、型別安全的 C++ hook 函式庫。把 hook 安裝進一個 render thread 可能正在執行那段被替換程式碼的行程，是最困難的情況，Splice 就是被這個情況磨出來的：透過鄰近 relay 達成原子性的五位元組安裝、嚴格的精確位置安裝、協調那些卡在被修補程式碼裡的執行緒，以及 1.2 起把一組 hook 當成一次 transaction 安裝 —— 執行緒只列舉一次、只暫停一次，全有或全無。這個 overlay 的啟動 log 量到的安裝時間，以及這幾筆樣本的限制，寫在 [Splice 1.2 的說明](https://github.com/allenk/splice#new-in-120)。Splice 是本 repository 的 submodule，寫進遊戲的程式碼任何人都能檢視。

Splice 1.3 加入另一種 hook method 的做法：不改函式的程式碼，改換物件 vtable 裡的指標。Overlay 只在 Direct3D 12 的 `Signal` 上這樣做，因為有一版 Windows runtime 讓這個函式開頭的指令短到放不下五位元組的 patch。換指標用的是 compare-and-swap：slot 裡還是 helper 從遊戲自己的 runtime 算出來的那個 `Signal`，才會換；已經被別的程式換掉的話，這個遊戲直接拒絕，不會疊上去。`Present` 還是原地 patch，因為 vtable 指標誰都能寫，同一個 slot 被別的 overlay 一寫就搶走了。詳見 [Splice 1.3 的說明](https://github.com/allenk/splice/blob/main/CHANGELOG.md#130---2026-11-15)。

## 桌面 OSD

### OSD 一覽

<img src="docs/images/osd-guide-zh-TW.jpg" alt="精簡 OSD 的圖解：標題列的狀態燈、O 按鈕、鎖頭與箭頭；下方的 Temp、Power、VRAM、GPU、CPU、RAM、NET 與 FPS 小卡；以及游標離開後取代按鈕的時鐘" width="760">

- **狀態燈**：保護狀態。
- **O 按鈕**：遊戲內 Overlay，點一下的作用和熱鍵相同（見 [O 按鈕](#o-按鈕)）。
- **標題列**：按住拖曳即可移動整個 OSD。
- **箭頭**：在精簡 OSD 與展開 OSD 之間切換。
- **鎖頭**：解鎖後可拖曳小卡調整順序或拉出第二排，調整完再鎖上。
- **時鐘**：游標離開後，鎖頭與箭頭會換成目前時間。
- **小卡**：Temp、Power、VRAM、GPU、CPU；RAM（數字是實體記憶體使用率，後方的曲線是虛擬 commit）；NET（接收 ↓、傳送 ↑，單位 MB/s）；FPS（影格率、繪圖 API、解析度與遊戲時間）。

鎖定時用來看數據，解鎖後用來調整版面。

<img src="docs/images/overlay-arrange.gif" alt="在 4K 遊戲畫面上：解鎖精簡面板，把小卡從兩排拖成一欄，再雙擊 RAM 與 NET 小卡" width="480">

（這段操作錄製於英文介面。）

舊版的一分鐘操作影片（在 4K 遊戲畫面上錄製）放在 [YouTube](https://www.youtube.com/watch?v=1urYDlP_he0)。

### 展開 OSD

<img src="docs/images/osd-expanded.png" alt="展開的 OSD：每個項目一條滿寬的曲線，FPS 那一條標示繪圖 API、解析度與遊戲時間" width="560">

每個項目各有一條最近 30 秒的滿寬曲線，數值在右側。（擷取自英文介面。）

螢幕高度不夠時，每一列會變矮，OSD 不會自己換成別種樣子。舊版在這種情況下會改成固定的幾張卡片，沒有 RAM、網路，也沒有曲線。

### 卡片

<img src="docs/images/osd-cards.png" alt="以卡片呈現的展開 OSD，一排兩張：溫度、功率、GPU、VRAM、CPU、RAM 各有讀值與曲線，溫度和 VRAM 標出最高值；NET 顯示雙向流量；Hosts 用直條顯示兩台配對的 PC；最下面的 FPS 標示繪圖 API 與解析度" width="560">

主視窗 OSD 大小旁邊的 **卡片** 勾選後，展開 OSD 改用卡片呈現：一排兩張，照你的排列順序，每張有完整讀值、視窗內的最高值、FPS 的影格來源，以及自己的曲線和門檻線。橫條與卡片用的是同一個視窗，切換時 OSD 不會移動，也不會改變大小。預設不勾選。（擷取自英文介面。）

改變 OSD 大小時，OSD 的右上角會固定不動，貼在螢幕右緣的 OSD 就會一直貼著。

### OSD 背景

主視窗的 **OSD 背景** 決定 OSD 底板有多實，從 100 %（不透明）到 0 %，預設 85 %。不管選哪一段，文字、曲線和警示都維持原來的清晰度。OSD 底下常常是白色視窗的話，90 % 以上比較好讀。遊戲內 overlay 用同一個設定。

### Compact 精簡 OSD

![精簡 OSD：一排八項即時數值與 30 秒迷你趨勢曲線](docs/images/osd-compact.png)

點擊 OSD 頂部的箭頭，可在完整圖表與精簡模式之間切換。精簡模式將每個項目顯示為一張小卡，含即時數值與最近 30 秒的迷你曲線。勾選 **RAM**、**網路**、**FPS** 各會增加一張卡；取消勾選後回到其餘項目的配置。箭頭會留在你點擊的位置：視窗往左延伸或縮回，所以連續點擊會在原地展開、收合。

預設會把所有啟用的項目排成一排。你也可以把它排成兩排：

![同一個精簡 OSD 排成兩排，每排四張](docs/images/osd-compact-two-rows.png)

也可以排成單欄，適合貼著螢幕邊緣：

<img src="docs/images/osd-compact-column.png" alt="同樣八個項目排成一欄" width="164">

（上面兩張排列示意圖擷取自英文介面。）

保護警報與遙測警示仍顯示於頂部；切換模式不會暫停監控或改變保護設定。兩種模式各自記得上次的位置。

### Tiny

精簡 OSD 可以收成頂部下方的一小格：每個項目一根直條，照你的排列順序，下面標著英文首字母 —— `T P G V C R F N`，主機是 `H` —— 不顯示數字。某個項目需要你看一眼時，它的直條會變亮、呼吸：規則跟[高負載程式](#高負載程式)相同，溫度與功率看保護狀態。FPS 那根只顯示現在跟最近的中位數差多少，不會變成警示。

收合鈕是 OSD 底邊正中央的小記號，游標移到 OSD 上才會出現。收合與展開都固定右上角，選擇會記住。遊戲內 overlay 也是同樣的樣子；右上角的箭頭照舊打開展開 OSD。

### 調整精簡 OSD 的排列

![解鎖精簡 OSD、拖曳小卡調整順序並移到第二排，然後再次鎖定](docs/images/osd-arrange-zh-TW.gif)

箭頭左邊的鎖圖示可切換鎖定與解鎖：鎖定時小卡不接收滑鼠，解鎖時才能拖動。鎖定是常態，因此畫得很低調；解鎖會轉為琥珀色，因為一個永遠置頂又接受拖曳的視窗，應該讓使用者知道。

解鎖後，按住一張小卡，放開在你要的位置即可：

- 放在同一排 —— 調整順序
- 放在該排下方 —— 移到第二排
- 放回第一排 —— 移回上排

每一排都可以只有一張，所以整個面板可以排成單欄。展開 OSD 也依照同一個順序。排列會被記住；系統匣選單的「重設 OSD 版面」可回到預設。

### 磁吸對齊

用頂部拖曳 OSD 時，它會被吸到所在螢幕的邊緣 —— 工作列的邊和螢幕本身的邊都會 —— 以及兩個螢幕的交界。拖過邊緣就會放開。按住 `Shift` 可以自由擺放。

整條頂部都是把手，按鈕也算在內：按下後移動就是拖曳，按下後不動就是點擊。OSD 移動時，外框會微微發亮。

### 時鐘

滑鼠離開 OSD 兩秒後，鎖頭和箭頭會讓出位置，改顯示目前時間 `23:59:59`；滑鼠一回來，按鈕立刻出現。O 會一直留著。排列處於解鎖狀態時按鈕也會保留，因為琥珀色的鎖是你一定不能錯過的提醒。OSD 從 overlay 後面回來時，會先顯示按鈕，直到滑鼠移過它一次。遊戲內 overlay 無法點擊，所以一律顯示時鐘。

### 遊戲時間

FPS 卡會顯示你玩了多久，以黃色標在曲線右下角：`42 min`，接著是 `7.2 hr`，最多 `99.9 hr`。只有在遊戲有穩定的影格率時才計時，所以 `Alt`+`Tab`、選單與載入畫面只會暫停，不會歸零。遊戲關掉重開會接著算。正在計時的遊戲超過三分鐘沒有影格率 —— 你換玩別的遊戲，或乾脆不玩了 —— 計時就交給當下正在玩的那個，並把它在這三分鐘裡累積的時間加回去。數值只存在記憶體，GTG 重新啟動就從頭算。

### 高負載程式

GPU、VRAM、CPU 或 RAM 持續偏高時，造成負載的程式名稱會出現在該項目的曲線上，精簡小卡與展開橫條都有。超過門檻八秒才算偏高，降到較低的門檻以下十秒後解除：

| 項目 | 超過 | 降到 |
| --- | --- | --- |
| GPU | 70 % | 55 % |
| VRAM | 70 % | 60 % |
| CPU | 80 % | 60 % |
| RAM | 85 % | 75 % |

一般負載下什麼都不顯示。名稱取自程式本身的描述（Windows 顯示語言），沒有就用執行檔名，再縮短：去掉版本號和 `-Win64-Shipping` 這類建置後綴，最多 20 個字。同一個程式的多個行程會合併計算；每個 `svchost` 依它承載的服務命名；WSL 與其他虛擬機直接標成 WSL、虛擬機器；GTG 認不出來的行程一律不標。電腦裝了兩張 NVIDIA 顯示卡時，GPU 與 VRAM 不標名稱，不用猜的。名稱太長時，桌面 OSD 用跑馬燈，遊戲內 overlay 每兩秒換一頁。

主視窗的 **高負載程式** 可以開關（預設開啟）。程式清單每秒讀一次，在低優先權的 thread 上跑，不碰 NVML，也不碰保護迴圈；這個 thread 用掉的 CPU 超過上限時會自己暫停一分鐘。顯示過的名稱會寫進診斷 log。

### Details

曲線上的名字只告訴你誰排第一，**Details** 把其他的也列出來。在展開 OSD 對 GPU、VRAM、CPU 或 RAM 雙擊（lane 或卡片都可以），同一個視窗、同一個頂部底下就換成前十名 app 的表格，排法跟工作管理員差不多：一列一個 app，附上它有幾個 process，GPU、VRAM、CPU、RAM、NET 五欄各自依佔整體的比例上色。一打開是照你雙擊的那個項目排序，點欄位標題可以換。沒在用的 app 不會列出來。（下圖擷取自英文介面。）

<img src="docs/images/osd-details.png" alt="在 RAM 開啟的 Details：前十名 app 依 RAM 排序，每列附 process 數，GPU、VRAM、CPU、RAM、NET 五欄依佔比上色，右上角是 Reclaim（回收），底部顯示每秒讀取 906 個 process" width="560">

- **精簡 OSD 也能開。** 每個 cell 雙擊都會開 Details，但 RAM 和 NET 維持原本的雙擊功能，主機則是開 [Host View](#host-view)。展開 OSD 頂部、chevron 左邊的列表按鈕會開在 GPU；沒有 GPU 欄時（NVIDIA GPU 不只一張，或 Windows 讀不到任何 GPU）開在 CPU。
- **到底是哪個 process。** 一個 app 可能有好幾個 process，同一個 `python.exe` 底下可能是兩個毫不相干的 server。所以 Details 每一列、每一欄都記下用量最大的那個 process。點 **應用程式** 標題，名稱會換成那個 process 的工作位置（工作目錄的最後一層），再點一次換成 PID。
- **打開它工作的資料夾。** 光看 `Python (4)` 吃掉 40 GiB VRAM，看不出是哪個專案。滑鼠停在那一列，底部會顯示那個 process 的 `PID · 路徑`；雙擊那一列，檔案總管就打開它的工作目錄。只限本機磁碟，網路路徑一律不開。GTG 只讀 64 位元 process 的工作目錄，只在 Details 開著時讀，而且從不讀 command line，因為裡面可能帶著金鑰。
- **RAM 算的是什麼。** App 各個 process 自己占用的記憶體，加上對映檔案最多的那個 process 所對映的檔案。有些模型 server 用對映的方式讀權重，權重也會算在它頭上；工作管理員的「處理程序」頁不算這一塊。
- **每個 app 的網路。** NET 欄單位是 MB/s，來自 Kernel-Network ETW trace。這個 trace 只在 Details 開著時跑，而且需要系統管理員權限，沒有的話欄位會直接說。流量算在 Windows 歸給誰的那一邊：跟別台機器之間的 SMB 算 System，WSL 經 NAT 往外送的流量完全看不到，Windows 與 WSL 之間的流量算在 Windows 這端。
- **動作。** 依 RAM 排序時，右上角是 **回收**（[釋放主機記憶體](#釋放主機記憶體)）；依 NET 排序時是 **測延遲**（[網路路徑的評價](#網路路徑的評價)）。

按 `‹` 回到 lane 或卡片。收合或隱藏 OSD 都會關掉 Details，遊戲內 overlay 也從來不畫它。表格的資料跟高負載程式來自同一個低優先權的 sampler，多出來的工作只在 Details 開著時做；就算 **高負載程式** 關著，開 Details 時它也會跑。

#### 結束 process

記憶體或 GPU 被某個程式吃光時，工作管理員可能要等很久才打得開，找起來也慢。在 Details 點一列，就選定那一列背後的 process，也就是底部那行標出 PID 的那一個，右上角的按鈕會變成 **結束**。按一下，按鈕變成 **確定？**，三秒內再按一次才會動作。

GTG 會先請程式自己關閉，跟按它的 X 一樣，然後等五秒。程式有回應但沒有關（可能在問你要不要存檔），GTG 就停在這裡，按鈕變成 **強制**，一樣要按兩下。程式沒有回應，或根本沒有視窗，就直接強制結束。

- 結束的是一個 process，不是整列。以 `Python (4)` 來說，是目前排序的那一欄用量最大的那一個。
- 強制結束時，程式裡沒存的東西會不見。
- GTG 不會結束自己、Windows 不能沒有的 process、系統核心的 process，也不會結束桌面殼層。除此之外，它打得開的都能結束，包括服務和虛擬機；它又是以系統管理員身分執行。按第二下之前，請先看清楚名稱。

### 可選的主機 RAM

**RAM** 預設勾選，主視窗、展開 OSD 與精簡 OSD 都會加上主機記憶體項目。實體記憶體使用率為前景主角；虛擬 commit 以另一個輔色繪在其後方，兩者同時可讀而不互相搶眼。

虛擬 commit 是以系統 commit limit 為分母，而該上限大於實體記憶體，因此 commit 曲線通常低於實體曲線。關閉後立即清除其紀錄。

讀值來自現有顯示更新節拍上的單次 `GlobalMemoryStatusEx` 呼叫，不增加任何相依，不在 200 ms 保護路徑上讀取，也不寫入 log。

### 釋放主機記憶體

![在 RAM 小卡上雙擊：工作進行時小卡落下方塊，結束後回報釋放了多少記憶體](docs/images/osd-ram-reclaim.gif)

在鎖定的精簡面板上雙擊 RAM 小卡，會請 Windows 收縮各行程的 working set 並釋放 standby list，然後回報拿回多少主機記憶體。工作在自己的執行緒上進行，小卡同時播放動畫 —— 那不是進度條，因為一次收縮要多久是由被收縮的行程決定的；它的作用是讓你看到訊息迴圈沒有被卡住。

過程中不會彈出任何視窗、不會搶走焦點，所以在遊戲前景時使用是安全的。若機器的變化小於雜訊，小卡會照實說，而不是宣稱有收穫。此動作要求面板處於鎖定狀態：解鎖是排列模式，拖曳與動作不能搶同一個手勢。

這是使用者主動對其他行程發動的動作，因此每次執行都會寫入 log。

### 可選的網路流量

**網路** 預設勾選，面板增加網路項目。單一小卡以兩條曲線同時呈現雙向流量，下方填入半透明漸層：上為接收，下為傳送。

數字是最近一秒的速率，算的是整張網卡，不是某一個程式。取用的介面是「預設路由實際使用的那一張」，每三秒重新確認一次，所以 VPN 連上或網線被拔掉時，它跟著流量走，而不是跟著開機時選定的名字走。計數來自現有顯示節拍上的 `GetIfEntry2`；只要讀值不可信就拒絕輸出而不是猜測 —— 計數倒退、間隔超過五秒、介面在中途換掉、或速率高於該連線的實體上限。

雙向一律以 **MB/s** 呈現。在這麼小的面積上，會變動的單位是讀不出來的 —— 眼睛讀的是數字而不是後綴，800 KB/s 擺在 12 MB/s 旁邊看起來反而比較大。

### 網路路徑的評價

![在 NET 小卡上雙擊：量測進行時小卡落下方塊，結束後回報量到的結果](docs/images/osd-net-verdict.gif)

雙擊 NET 小卡，會量測前景程式的 TCP 連線並給出評價：以毫秒表示的延遲、一個顏色，以及三格訊號圖示。

上面這段是對著遊戲的真實執行，結果是 `--` —— 連線有被觀察，但在時間窗內沒有一條承載足夠的流量可供量測。對一個以 UDP 遊玩的遊戲來說，這就是誠實的結果；這裡放的是它而不是一段好看的，因為這個手勢值得讓人知道，而結果並不保證有用。

所有數字都來自 Windows TCP stack 原本就在為那些連線累計的計數 —— 來回時間、其變異、重傳、重複 ACK、逾時。為了計時而發送、開啟或解析任何東西的事一件都沒有做；量到的也只有前景那個程式自己的連線。

**它不宣稱的事。** 這個動作同時會丟棄快取的路徑狀態並重新解析下一跳。那一項經過對照組實測，結果落在雜訊以下，所以它被定位成「嘗試」，絕不會被回報成「改善」。被承諾的是評價這一半：就算什麼都沒有變好，你仍然對自己的連線多知道一件真的事。

讀評價之前有兩個限制值得先知道：

- **只有 TCP。** Windows 不提供 UDP 的逐連線統計，而許多遊戲的遊玩流量走 UDP。那樣的遊戲會顯示 `no TCP` 而不是一個評價。
- 本版本**只看 IPv4**。

沒有評價時，小卡會說是哪一種原因：`no TCP` 表示該程式沒有已建立的 IPv4 TCP 連線，`no app` 表示前景沒有可詢問的程式，`denied` 表示統計被拒絕，`--` 表示連線有被觀察，但沒有一條在時間窗內承載足夠的流量可供量測。

評價取的是所有量到的連線中**最差**的那條，而不是平均 —— 一個遊戲有一條連線健康、另一條在逾時，並不等於「還好一半」。這條規則對遊戲是對的（少數幾條、全都連到遊戲伺服器），對持有大量不相干連線的瀏覽器則過於悲觀。

## 影格率

**FPS** 預設勾選，主視窗增加一條 FPS 歷史，OSD 增加一張 FPS 卡。它跟隨目前前景程式，讀值來自 Windows 自己的事件追蹤（ETW）—— 量測不注入任何東西，有沒有 overlay 都能用。FPS 收集器不參與獨立的 200 ms 保護迴圈。

**計算什麼，取決於畫面怎麼上屏**，而 GTG 現在分得出這兩種情況：

- **合成（composed）** —— 由 Windows 的合成器（DWM）把遊戲畫面放上螢幕。GTG 計算真正上屏的影格，所以在 120 Hz 螢幕上每秒算圖 240 格的遊戲，讀值是 120。
- **Independent flip** —— 畫面跳過合成器，直接翻到螢幕上；大多數全螢幕或無邊框遊戲在上方沒有東西蓋著時都是這樣。Windows 不會為這條路徑提供逐格的上屏確認，所以 GTG 計算遊戲送出的影格，由 graphics kernel 統計。

遊戲在執行中可能在兩者之間切換 —— 上方蓋了 overlay 或通知時，Windows 就得合成它 —— 讀值會跟著變。舊版只處理合成路徑，遇到走 independent flip 的遊戲，可能只顯示真實數字的一小部分，甚至完全沒有讀值；1.0 兩者都修正了。

Vulkan 與 OpenGL 不會產生 composition token，讀值是送出的影格率，自 0.13 起就是如此。

在能夠判斷的情況下，卡片同時標示產生這個數字的來源：`D9`、`D11`、`D12`、`VK` 或 `GL`，以及程式實際送出的解析度。無法辨識的部分就不顯示 —— 不做任何猜測。這裡的解析度是程式送上畫面的 swapchain；對使用 DLSS 或 FSR 放大的遊戲而言就是它的輸出尺寸。

32 位元的程式也讀得到（遊戲內 overlay 仍然只支援 64 位元遊戲）。一個程式有兩個視窗、更新得差不多快時，GTG 讀前景的那一個。

暖機、切換焦點，以及前景程式根本沒有在上屏的時候會顯示 `-` —— 閒置的程式沒有影格率。曲線上的暗色連接僅維持視覺連續，**不代表該段量到了 FPS**。

## 主機

**主機（Hosts）** 讓同一個區域網路裡的 GTG 互相看到彼此。每一台配對過的機器都會出現在第九個項目 **主機** 裡，這個項目可以跟其他項目一樣排列：精簡 OSD 是一張小卡，最多列四台，每台有溫度、VRAM、GPU、CPU 四根直條，配對超過四台時標出 `4/6` 這樣的數量；展開 OSD 是一條獨立的橫條；Tiny 則是 `H` 那根直條。有警示的主機排在前面。

主機功能預設關閉。從主視窗或 tray 選單打開 **主機...**，勾選 **主機**，然後配對兩台機器：

1. 在其中一台按 **產生配對碼**，畫面會顯示一組 `GTG-` 開頭的配對碼，以及同一組碼的 QR code。配對碼只能用一次，十分鐘內有效。
2. 在另一台把它貼到 **貼上另一台 GTG 的配對碼**，按 **加入**。

<img src="docs/images/hosts-zh-TW.png" alt="全部更新完成後的主機視窗：兩台配對的主機在線上、版本 1.2.5、顯示已更新，下方是本機的更新來源與更新按鈕，再下方是配對碼和它的 QR code" width="495">

*截圖裡的主機名稱、位址和配對碼都是示範用的。*

配對碼帶著第一台的位址、連接埠和一次性的密鑰；兩台機器據此協商出這一對專用的金鑰（ECDH P-256），以 DPAPI 保存。打錯大小寫、多了空白或連字號、`O` 打成 `0` 這類小錯會自動容錯，真的打錯字則會被檢查碼抓到。最多可以配對 16 台。配對是一對一的：A 分別和 B、C 配對，B 和 C 要自己再配對一次才看得到對方。

**網路上傳了什麼。** 每台機器每秒送一個 UDP 封包給每台配對的主機，內容就是自己面板上顯示的東西 —— 每個項目的讀值與直條、保護狀態、名稱與版本 —— 以 AES-256-GCM 加密，收到後先驗證才讀內容。收到的東西都不能改變任何設定、功率限制或保護狀態，也不經過任何伺服器。只有產生配對碼的那台會在固定連接埠上接收，預設 **29480**（可在主機視窗改成 1024 到 65535），所以 Windows 防火牆的提示只可能出現在那一台。主機結束、登出或進入睡眠時會先告知，顯示為離線；十秒沒有消息則顯示為失聯，這算警示。

### Host View

主機項目最多只放得下四台。對它雙擊（鎖定的精簡 OSD 上的小卡、展開 OSD 的橫條或卡片都可以），同一個視窗會換成每台主機各一頁，所有配對的主機都看得到：

- **連線**：在線、延遲、失聯或離線，持續了多久、位址，以及最後一次收到是什麼時候。
- **評估**：那台主機對自己下的結論，例如保護待命、維持在安全功率、持續高負載、接近觸發溫度、只監看。GTG 照對方送來的理由顯示，不會自己拿數字再判斷一次。
- **版本**：跟這台比是新是舊，以及它的更新來源有沒有更新的版本。
- **讀值**：你的 OSD 上有哪些項目，就各畫一條長條。

最上面可以前後翻頁，下面一排小方塊點一下就跳到那台，顏色就是那台的評估。失聯或離線的主機，頁面會留著最後收到的讀值，畫成灰色並標出收到的時間。按 `‹` 回到原本的畫面。

### 更新配對的主機

主機視窗會列出每台主機的版本和它的更新進度，也可以要求某台更新到本機來源上的版本：

- **更新** 要求一台更新；**強制更新** 還能重新安裝同一版，或退回較舊的版本（不會低於 1.2.0）。
- **全部更新** 一次一台：等這台以新版回來，才換下一台；遇到沒有成功的就停下。

被要求的主機從它自己的更新來源安裝，自己做所有檢查，就跟它自己的使用者按了同意一樣。只有那台勾選 **允許其他主機要求這台更新** 時才會接受 —— 預設勾選；只想手動更新的機器請取消勾選。一般的要求 30 分鐘內最多執行一次；強制更新不受這個限制。要求裡只有版本，程式碼一律來自那台主機自己的來源。

### 主機記錄檔

Tray 選單的 **輸出主機記錄檔**（預設關閉）會在診斷 log 旁邊寫 `GpuThermalGuard-hosts.log`：每五秒一行 JSON，內容是這台的主機狀態與每台配對主機的讀值，給同一台電腦上的其他程式讀。檔案上限 1 MiB，另外保留一個舊檔；裡面沒有位址、連接埠、金鑰或配對碼。

## AI agent（MCP）

GTG 旁邊的 `gtg-mcp.exe` 是一個 [Model Context Protocol](https://modelcontextprotocol.io) server。它由 agent 的 client 啟動，透過標準輸入輸出溝通，以一般權限執行，不開任何網路連接埠。它把 agent 的要求轉給正在執行的 GTG，准不准由 GTG 決定。

一個實際的用途是替某個工作找出合適的功率上限：agent 試一個上限、跑一次工作、量它花了多少能量、時脈撐在哪裡，再互相比較。

### 你允許什麼

你沒開之前，全部都是關的。在 tray 圖示上按右鍵，選 **Agent 存取...**，勾選 agent 可以做的事：

| 勾選 | 允許 | 要知道的事 |
| --- | --- | --- |
| **讀取** | 保護狀態與讀值、高負載的程式、配對主機、事件 | 回答裡會有程式名稱和你的主機名稱 |
| **調整功率** | 試用一個工作功率上限 1 到 60 分鐘，或把它存下來，都限制在你設定的範圍內 | 試用時間到會自動回到已保存的上限；存下來的會一直有效，跟 **保存並套用** 一樣 |
| **變更保護設定** | 安全功率、觸發溫度、Auto Restore | 保護可能因此變弱，例如觸發溫度被調高 |
| **解除鎖定** | 過熱觸發之後，等顯示卡冷卻，按下 **Restore** | 驅動重置後的鎖定不行，只有你能解除 |

- **勾選的事，以你的帳號執行的任何程式都做得到**，不只是 agent。GTG 只確認是哪個使用者在要求，分不出那是 agent 還是別的程式。
- **Agent 不能替自己勾選**，主視窗不接受的設定，它也設不進去。
- **保護照常運作，而且優先。** 試用期間過熱的話，試用立刻結束，顯示卡降到安全功率。
- **每一次變更、每一次拒絕，都會寫進診斷 log。**
- 全部不勾時，GTG 不會開任何通道。取消勾選並儲存就立刻關閉，進行中的試用也會結束。

### 設定方式

```powershell
.\gtg-mcp.exe --setup
```

會印出安裝說明，裡面是你這台電腦上的實際路徑。同一份說明也在 GTG 寫在自己旁邊的 `gtg-mcp-README.md`，以及 **Agent 存取...** 裡的 **複製安裝說明**。把它交給你的 agent，或自己在 client 裡加一個 server：命令就是 `gtg-mcp.exe` 的完整路徑，不需要參數。GTG 不會去改任何 client 的設定。

| 工具 | 做什麼 |
| --- | --- |
| `gtg_status` | 保護狀態、讀值、設定、你允許了什麼、進行中的試用 |
| `gtg_top_apps`、`gtg_hosts`、`gtg_events` | 高負載的程式；配對主機和它們的讀值；觸發、變更與驅動事件 |
| `gtg_measure` | 觀察顯示卡一段時間：能量、平均與最高功率、時脈，以及是什麼壓住了時脈。它自己讀顯示卡，不改任何東西，也不需要 GTG |
| `gtg_try`、`gtg_apply` | 暫時試一個工作功率上限；把設定存下來 |
| `gtg_revert`、`gtg_restore` | 結束試用，或還原 agent 改過的設定；解除鎖定 |

沒有 MCP 的程式，也可以從命令列用同樣的工具：`gtg-mcp.exe --list`、`gtg-mcp.exe --json gtg_status`。

Agent 介面是全新的功能。建議先只勾 **讀取**，有需要再開其他的。

## 主題

**主題**清單提供 **自動**（跟隨 Windows 的應用程式模式，GTG 執行中切換也會跟著變）、**深色** 與 **淺色**。淺色就是傳統的 Windows 外觀。高對比模式一律使用系統自己的配色；無法繪製深色控制項的 Windows 版本會退回淺色，不會出現一半深一半淺。深色主題以 [darkmodelib](https://github.com/ozone10/darkmodelib) 繪製，編譯在 EXE 內。

## 緣起

這個專案源自一張長時間執行 AI 推理的 RTX PRO 6000 Blackwell Workstation Edition。持續負載下，Windows 偶爾會發生 TDR 或失去 GPU；反覆出現的事故特徵包括：

- GPU 風扇突然全速運轉；
- 事故前後 telemetry 經常落在約 88–93 °C；
- driver/GPU reset 後不一定能正常恢復；
- 無人看管的長時間 AI 推理因此存在風險。

把 600 W 功率限制固定降到 350 W 後，系統明顯更能穩定工作，但永久限制功率是很粗略的 workaround。真正需要的是一個小型 guard：持續看守溫度、在韌體或驅動保護路徑失效前介入、保存事故樣貌，並在明確允許恢復之前保持安全功率鎖定。

常見的遊戲調校與風扇控制工具不是不支援這張工作站顯示卡，就是無法實作所需的「溫度觸發 → 降功率 → 冷卻 → 人工或明確啟用的自動恢復」策略。NVIDIA App 能顯示資料，但不提供這個控制流程；NVML 則具備正式的 power-limit 路徑，因此 GpuThermalGuard 專注在這個狹窄且可讀回驗證的機制。

## VBIOS 與 RMA 背景

本專案不宣稱所有黑畫面或 TDR 都有相同原因。不過，RTX PRO 6000 Blackwell 的查證確實發現一些與早期 VBIOS 有關的案例：

- 一則 [RTX PRO 6000 黑畫面回報](https://forums.developer.nvidia.com/t/nvidia-rtx-6000-pro-blackwell-workstation-screens-keep-going-black/351107) 中，受影響顯示卡經更換並取得較新 VBIOS 後，回報者表示問題已解決。
- NVIDIA 論壇對 [RTX PRO 6000 VBIOS 取得方式](https://forums.developer.nvidia.com/t/rtx-pro-6k-bwe-vbios-how-to-obtain/366329) 的說明指出，不同通路可能有各自的 SKU 與 VBIOS 客製版本，正確的 field updater 或 RMA 必須經 reseller/distributor 鏈取得。
- 後續的 [韌體通路討論](https://forums.developer.nvidia.com/t/rtx-pro-6000-blackwell-workstation-edition-vbios-too-old-for-mig-98-02-52-00-02-how-to-obtain-update/374970) 再次提醒：Subsystem ID 本身不足以判斷支援通路，應由 reseller 或 distributor 依序號確認。

不要把其他板卡或通路 SKU 的 ROM 拿來交叉強刷。GpuThermalGuard 的定位是在等待官方韌體或售後處理期間降低風險，不是取代官方修復。

## 設計理念

- **原生、小型**：C++20、Win32、WTL、GDI/GDI+；主程式沒有瀏覽器 runtime 或 GPU UI backend。
- **獨立保護迴圈**：專用高優先權 worker 以 200 ms 為目標節拍；UI repaint、OSD、FPS 與 overlay 都不會影響保護排程。驅動呼叫仍可能阻塞，因此不是硬即時保證。
- **Fail-safe 狀態機**：硬溫度門檻不會被 debounce 或平滑化掩蓋。
- **寫入必須驗證**：功率限制寫入後必須讀回，否則不宣稱保護成功。
- **安全鎖定**：觸發後維持安全功率；穩定冷卻後才允許人工或明確啟用的自動恢復。
- **立即重新武裝**：自動恢復不會停止或放寬監控；重新過熱可立即再次觸發。
- **保存事故證據**：歷史 telemetry、log、觸發次數與溫度歷史上的觸發標記、wall-time 與自動／手動 PNG snapshot。
- **注入只在你決定時發生**：桌面 OSD 與 FPS 都不注入、不 hook。只有 overlay 會寫進遊戲，而且只寫進前景那個遊戲，只在你按下熱鍵時。
- **Standalone 部署**：MSVC runtime 靜態連結，不需安裝程式、不需安裝 runtime。`GpuThermalGuard.exe` 只需要 Windows 系統 DLL 與 NVIDIA driver 的 `nvml.dll`；`gtg_overlay.dll` 和 `gtg-mcp.exe` 只需要 Windows 系統 DLL。
- **網路用得很少**：每天一次 HTTPS 檢查本 Repository 的 Release（可以關掉）；只有開啟主機功能時，才會以 UDP 連到你配對的機器；只有你選擇提供版本給其他 GTG 時，才會為你列出的位址開一個連接埠。沒有遙測、不需要帳號，也沒有我們自己的伺服器。

## 監控內容

- GPU 型號、VBIOS 版本、溫度與韌體溫度門檻
- 板卡功率與目前／預設功率限制
- VRAM 百分比與 GiB
- GPU Loading
- CPU Loading
- 可選的主機 RAM 使用率，並在其後方顯示虛擬 commit
- 可選的網路流量，取預設路由介面，雙向合併於同一張小卡
- 可選的前景遊戲 FPS：合成時計上屏影格，independent flip 時計送出影格，也支援 Vulkan 與 OpenGL
- FPS 卡上的遊戲時間
- 保留一小時 telemetry、可拖曳的固定五分鐘主面板視野
- 精簡、不搶 focus 的 30 秒 always-on-top OSD，以及畫在 Direct3D 11／12 遊戲內的同一個面板
- GPU、VRAM、CPU 或 RAM 高負載是哪個程式造成的
- 區域網路上配對的其他 GTG（主機）
- GPU 驅動回報給 Windows 的錯誤與重置

### 沒有 NVIDIA GPU 時

這時沒有東西可以保護，狀態列會直接說明。GPU 和 VRAM 用量改由 Windows 提供，讀的是自有記憶體最多的那張顯示卡；溫度則要驅動有回報才有。功率不顯示，因為 Windows 沒有以瓦特為單位的數字。內顯用的是系統記憶體，所以 VRAM 會算它用掉的全部，跟工作管理員的「GPU 記憶體」一樣。Details 和高負載程式也用同一張卡的資料。

沒有資料來源的項目不會出現在 OSD 上，你的排列會留著。只有 Microsoft 基本顯示介面卡的虛擬機，看不到任何 GPU 項目。

## 保護流程

1. 每 200 ms 讀取 NVML telemetry。
2. 達到設定溫度立即觸發；或由經確認的升溫預測規則判斷即將跨越門檻。
3. 寫入安全功率並讀回驗證。
4. 鎖定保護狀態、保存觸發次數、寫入事件紀錄、在溫度歷史上標出觸發點，並擷取主面板快照。
5. 冷卻期間持續維持安全功率。
6. 穩定冷卻完成後，只允許人工恢復，或在使用者明確勾選 **Auto Restore** 時自動恢復。
7. 恢復正常功率後讀回驗證，並立即重新武裝保護迴圈。

累計觸發總數會跨越重啟、人工／自動恢復與 **保存並套用** 持續保留。使用 **本輪觸發** 旁的 **重設** 開始新一輪測試，不會中斷保護或清除累計總數。

**工作功率上限 (W)** 是運作時的功耗牆。**保存並套用** 會透過保護 worker，在安全條件允許時要求套用；不會強行把已鎖定或高溫中的 GPU 恢復到工作功率。未套用的編輯會讓按鈕變成橘色；請以目前功率限制與狀態欄確認驗證結果。

啟動 GTG 不會調高功率上限。不過重新開機或驅動重置後，顯示卡可能回到它自己的預設值。所以每次啟動、或遙測中斷後恢復，保護進入待命時，GTG 會拿顯示卡跟你保存的 **工作功率上限** 比一次，比較高就降到這個上限。1.3.17 以前，顯示卡會停在預設值，直到你按下套用。

### 驅動重置之後

溫度不是唯一的警訊。GPU 驅動被重置（TDR）之後，Windows 常常還能再跑一陣子才開始不穩。GTG 最初那台工作站記錄到的四次重置，到重新開機或當機為止，最短也有三分鐘。只要有人提醒，就來得及存檔。

GTG 會聽 Windows System log 裡 GPU 驅動回報的事件。它等 log 自己發出的訊號，不輪詢。

| Windows 記錄到 | GTG 會做什麼 |
| --- | --- |
| 驅動被重置 | 跳出警示，設成安全功率，並維持到你恢復正常功率為止 |
| 驅動回報錯誤，但沒有重置 | 跳出警示；功率上限不變 |

警示是一個視窗，不是系統通知。它在最上層，不搶焦點，響一聲，一直留到你按 **知道了**。遇到重置時，它只說三件事：存檔並備份、停掉 GPU 工作、重新啟動 Windows。請選 **重新啟動**，不要選 **關機**，因為開著快速啟動時，關機會保留驅動當時的狀態。重新開機後，同一筆紀錄會再出現，列出該先檢查什麼，還有一個按鈕可以打開事件檢視器，直接看那幾筆事件。Tray 選單的 **上次驅動事件...** 隨時可以再叫出來。

重新開機後，GTG 仍然記得這次鎖定，一啟動就先設成安全功率。**Auto Restore** 不會解除它。等顯示卡冷卻，從 tray 選單選 **恢復正常功率...** 才會解除。

它做不到的事：

- **它擋不住它回報的那次重置。** 重置之後驅動可能沒有回應，這時警示會寫明安全功率還沒確認，GTG 會繼續試。
- **安全功率要低於工作功率上限才有用。** 沒有這樣設定的話，重置時只示警。
- **它不會確認是哪張 GPU 被重置。** Windows 有一種通用的顯示驅動重置紀錄（`Display` 事件 4101），不管講的是哪個驅動，GTG 都算數。所以電腦裡如果還有 AMD 或 Intel 的顯示晶片，它們重置時，NVIDIA 卡也會被降到安全功率。裝了兩張 NVIDIA 卡時，任何一張重置，都會讓 GTG 保護的那張降功率。手動恢復就能解除。
- **這個警示目前還不能關掉。** 相隔不到一分鐘的回報只算一次，但驅動常常記錄錯誤的機器，還是會常常看到它。
- 功率上限由 GTG Service 控制時，只示警，不降功率。獨佔全螢幕的遊戲會蓋住這個視窗，但聲音還是聽得到。

### 首次執行：先只監控，直到你自己決定

初始功率設定從卡片讀出，而不是寫死的常數。350 W 這個常數在 320 W 的卡上根本寫不進去，在 600 W 的卡上則是砍掉 42%。因此首次執行時：

- **工作功率上限** 取「目前已經生效的那個限制」。若改用卡片的預設值推導，等於在沒有問過使用者的情況下，把一個刻意調低過的人的限制**往上調**。
- **安全功率** 取「卡片預設限制」與「目前限制」兩者中較低的那個。
- **觸發溫度** 取驅動回報的 GPU slowdown 門檻**減一度**。

在一張沒有人動過的卡上，工作與安全兩個值會相等 —— 而兩值相等就代表沒有可降的空間，於是 GpuThermalGuard **只監控、不保護**。這是刻意的：另一種選擇是一個在主人從未選擇過安全功率的機器上，默默開始砍功率的工具。首次執行會有訊息說明，狀態列也會顯示 *Monitoring at 200 ms; set a Safe Power to enable protection*，直到你設定一個低於工作上限的安全功率並套用為止。

兩個值都會被夾進卡片自己回報的範圍，因此無法輸入硬體會拒絕的限制。

恢復失敗會保留鎖定，並嘗試寫回安全功率與讀回驗證。每次鎖定的自動恢復最多嘗試三次、間隔至少五秒，每次仍須通過新鮮的冷卻檢查；永久性錯誤會提早停止重試。Log 保留寫入與讀回證據，人工恢復仍可使用。

OSD 在安全功率鎖定期間顯示 **ALERT**，包含等待恢復的階段。延遲的顯示採樣會標記出來，不會默默冒充即時資料；保護核心的遙測中斷另由保護機制處理。

## 更新

GTG 啟動兩分鐘後檢查一次本 Repository 在 GitHub 上的 Release，之後每天一次；檢查失敗時，一小時內會再試。一次檢查就是一個 HTTPS 請求，讀最新 Release 的 `gtg-update.json`，user agent 是 `GpuThermalGuard/<版本>`；不會送出任何關於這台電腦的資料。有新版時，tray 會通知一次，並在圖示上加一個小紫點，直到你更新為止。

你在 tray 選單選 **更新到 <版本>...** 之前，什麼都不會安裝。選了之後，GTG 會：

1. 下載這個 Release 的檔案，逐一比對該 Release `gtg-update.json` 裡列的 SHA-256，存到 EXE 旁邊的 `_gtg_update`，這個資料夾只有系統管理員能寫入；
2. 等一個不影響保護的時機 —— 保護在待命狀態、GPU 比觸發溫度低至少 15 °C、沒有遊戲正在用 overlay；沒有 NVIDIA GPU 的機器只看 overlay 這一項；
3. 交給編譯在 EXE 裡的一小段 PowerShell 腳本，然後結束自己；腳本替換檔案、啟動新版，保護因此暫停幾秒；
4. 新版沒有正常啟動，就換回原本的版本。

用 no-overlay 套件安裝的，更新後仍然沒有 `gtg_overlay.dll`。兩種套件的 `gtg-mcp.exe` 都會跟著 GTG 一起更新；agent 的 client 若正開著它，會繼續用舊的，重新連線後才換成新的。Tray 選單另有 **檢查更新**、**從來源重新安裝 <版本>...** 與 **取消更新**。

**更新信任的是什麼。** 從 1.2.6 起，Release 用專案自己的憑證簽章，就是 [`tools/update/public-release-signer.cer`](tools/update/public-release-signer.cer)。它的 SHA-256 編在 GTG 裡：沒有設定自己的簽章釘選時，從 GitHub 更新的每個檔案，都要帶著這張憑證的有效簽章才會安裝。每個檔案也都要符合該 Release 自己清單裡的 SHA-256；下載走 HTTPS，憑證與撤銷狀態由 Windows 檢查，重新導向只接受 GitHub 自己的主機。這張憑證是自簽的，不是憑證機構發的，所以 Windows 會顯示未知的發行者。這個簽章是給 GTG 的 updater 檢查用的，不是 Windows 替我們擔保的身分。這些檔案跟 ZIP 一樣有 build-provenance attestation。

Tray 選單的 **更新設定...** 可以調整整台電腦的設定：

- **更新來源。** 留空就是 GitHub。填入 `\\server\share\GTG` 這樣的 UNC 路徑，就改用區域網路上的共用資料夾；`tools/update/publish-update.ps1` 可以把建置好的版本發佈上去。GTG 以系統管理員身分執行，看不到對應的磁碟機代號，所以共用資料夾必須填 UNC 路徑。也可以填另一台 GTG 的位址 `http://192.168.0.x`，直接從那台更新：只接受私有 IPv4 位址，沒寫連接埠就是 TCP 29481。
- **提供這台的版本。** 讓你列出的私有位址或範圍裡的 GTG，下載這台正在執行的版本，給不該連到網際網路或共用資料夾的機器用。預設關閉；清單是空的就誰都不給。GTG 不會改防火牆。自己建置的版本沒有簽章，其他 GTG 會拒絕。
- **自動檢查更新。** 取消勾選後，只有你按 **檢查更新** 時才會檢查。
- **簽章釘選。** 程式碼簽章憑證的 SHA-256。設定後，不論來源，只安裝由那張憑證簽署的檔案；從 GitHub 更新時，它取代專案自己的憑證。這是給自己簽署版本的共用資料夾用的。來源是另一台 GTG 時一定有釘選，你沒設就用專案自己的憑證，而且不會裝比較舊的版本。

安裝了 GTG Service（更新還不會替換 service）、Smart App Control 開著（它會擋下新版，連退回舊版也會被擋），或 GTG 是從網路資料夾執行時，GTG 都不會更新。配對的主機可以從主機視窗更新（[更新配對的主機](#更新配對的主機)）。

## 語言與設定

首次執行預設 English；可從 **語言** 清單切換正體中文。兩種語言都內嵌在 EXE，選擇保存在目前使用者：

```text
HKCU\SOFTWARE\GpuThermalGuard\UiLanguage
```

主題、OSD 位置、overlay 與熱鍵的選擇也存在 `HKCU\SOFTWARE\GpuThermalGuard` 底下。保護參數與持久化狀態位於：

```text
HKLM\SOFTWARE\GpuThermalGuard
```

更新設定屬於整台電腦，放在 `HKLM\SOFTWARE\GpuThermalGuard\Update`，所以只有系統管理員能改變 GTG 從哪裡更新。Agent 可以做什麼也是這樣保存，放在 `HKLM\SOFTWARE\GpuThermalGuard\Agent`。

程式需要系統管理員權限，因為修改 NVIDIA power limit 與寫入機器層級保護設定都需要 elevation。版本號顯示在主視窗的標題列。

## 執行模式

預設為系統匣模式：

```powershell
.\GpuThermalGuard.exe
.\GpuThermalGuard.exe --tray
```

預設／Tray 啟動會由不載入 NVML 的 supervisor 管理監控子程序，兩者使用同一支 EXE。子程序異常失敗後會採退避重試與保守的恢復檢查；使用者明確 Exit 則結束程式。這可縮短中斷，但無法保證驅動故障期間完全沒有保護空窗；不需要另外安裝 supervisor service。遊戲掛著 overlay 時，會多一個 overlay helper 行程，遊戲結束它就結束。`gtg-mcp.exe` 由 agent 的 client 啟動和結束，跟 GTG 無關。

同一支 EXE 也包含 SCM service entry point：

```text
GpuThermalGuard.exe --service
```

`--service` 必須由 Windows Service Control Manager 啟動，不能當成一般互動命令使用。目前不提供 installer，建議以 Tray 模式執行。

## 從原始碼建置

需求：Windows 10/11 x64、Visual Studio 2022 Desktop C++、CMake 3.24+、Ninja、[vcpkg](https://github.com/microsoft/vcpkg)（需設定 `VCPKG_ROOT`；overlay 用的 Dear ImGui 由 `vcpkg.json` 取得），以及執行時提供 NVML 的 NVIDIA driver。

```powershell
git clone --recurse-submodules https://github.com/allenk/GpuThermalGuard.git
```

在 Visual Studio 2022 Developer PowerShell 中：

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
ctest --preset windows-x64-release --output-on-failure
```

輸出：

```text
out\build\windows-x64-release\GpuThermalGuard.exe
out\build\windows-x64-release\gtg_overlay.dll
out\build\windows-x64-release\gtg-mcp.exe
out\build\windows-x64-release\GpuThermalGuardProbe.exe
```

加上 `-DGTG_FEATURE_OVERLAY=OFF` 可建置不含 overlay 的版本，不需要 vcpkg 與 Splice。加上 `-DGTG_FEATURE_UPDATE=OFF` 則建置不含更新功能的版本。`-DGTG_FEATURE_MCP=OFF` 不含 agent 介面，preset 預設打開它。`GTG_FEATURE_CKP` 是關的，它用來顯示一個沒有公開的私人程式的工作。`GpuThermalGuardProbe.exe` 是開發用工具，只從原始碼建置，不放進下載檔；它完全唯讀，不會呼叫任何 NVML setter。

## Log 與 Snapshot

當 EXE 目錄不可寫時，會使用：

```text
%LOCALAPPDATA%\GpuThermalGuard\logs
%LOCALAPPDATA%\GpuThermalGuard\snapshots
%PROGRAMDATA%\GpuThermalGuard\logs     (Service)
```

Snapshot 可由主視窗與系統匣選單建立，也會在溫度保護觸發後自動保存。即使視窗隱藏，仍會在不搶 focus 的情況下繪製並保存主面板 client area。

## 桌面以外：私人 System Monitor 延伸實驗

長時間 AI 推理不一定有人守在工作站旁。另一個獨立、私人的 **System Monitor** 正在探索遠端瀏覽器儀表板：集中顯示 GPU／CPU 活動、實體記憶體與 commit 使用量、磁碟容量，以及 GTG 保護事件。

GTG 維持本機、standalone 設計。獨立 collector 把 GTG log 當作其中一個資訊來源，另外收集主機資源，再上傳到有存取控制的 Web 應用。網路連線不參與 GTG 的溫控決策；log 時間戳與過期標示用來區分歷史證據與即時狀態。

<img src="docs/images/remote-system-monitor.png" alt="私人 System Monitor：GTG 保護事件與系統資源總覽" width="760">

點選指標可查看 detail，調整時間範圍與圖表尺度。VRAM 範例也展示私人、固定動作的 WSL 推理工作流程，可停止或啟動模型；這些動作屬於獨立 companion，不是 GTG 保護控制器。截圖保留先前失敗與後續成功的歷史紀錄。

<details>
<summary>展開私人 VRAM detail 與推理工作流程範例</summary>

<img src="docs/images/remote-vram-detail.png" alt="私人 VRAM detail：模型選擇、限定的 WSL 動作與操作歷史" width="760">

</details>

**僅供預覽：** System Monitor、collector、後端、權證與遠端控制尚未開源，也不包含在此 repository 或 GTG release。截圖展示的是可能的整合應用，不是已提供的 GTG 功能或對外開放的託管服務。GTG 本機保護不需要雲端帳號或網路連線。

## 目前限制

- 只支援 Windows。保護需要 NVIDIA GPU，以及它的 driver 提供的 NVML；沒有的話，GTG 只監看。
- 現行版本保護單一選定／預設 GPU；多 GPU policy 尚未完成。
- 尚未提供 installer 或 service 管理 UI。
- 無法保證攔截所有 TDR、driver reset、感測器突然失效或硬體故障。
- 遊戲內 overlay 只支援原生 64 位元的 Direct3D 11 與 12 遊戲；不支援 Vulkan、OpenGL、Direct3D 9、32 位元遊戲與 HDR。有 anti-cheat 的遊戲可能拒絕它。
- 主機功能只在同一個區域網路、透過 IPv4 運作。
- 驅動重置的處理，是用記錄下來的事件測試的，GTG 還沒有帶著這個功能遇過真正的重置。它分不出來的情況，以及警示不能關掉這件事，寫在[驅動重置之後](#驅動重置之後)。
- Agent 介面是新功能。改功率的部分是對著模擬的顯示卡測試的，在真卡上只用過讀取；還沒有 agent 用它改過真卡的功率。
- 沒有 NVIDIA GPU 時的讀值，目前只在 Intel 內顯上核對過，還沒有在 AMD 或 Intel 的獨立顯示卡上試過。
- 安裝了 GTG Service 或 Smart App Control 開著時不會更新。
- Release 用專案自己的憑證簽章，不是憑證機構發的，所以 Windows 會顯示未知的發行者。
- 安全功率與觸發溫度必須依實際硬體審慎設定。

## 發佈完整性

Release 由 tag 驅動。Workflow 會驗證版本一致性、在 GitHub Actions 建置與測試、產生 `SHA256SUMS.txt`，並為兩個套件與更新用的檔案都發佈 build-provenance attestation。程式與 overlay DLL 會先用專案自己的憑證簽章、驗證，再封裝；沒有簽章就不發佈。1.2.5 以前的版本沒有簽章。Release Notes 取自 [CHANGELOG.md](CHANGELOG.md)。

下載 Release 壓縮檔後，可驗證該檔案是否確實由本 Repository 的 GitHub Actions workflow 產生：

```powershell
gh attestation verify .\GpuThermalGuard-<version>-windows-x64.zip -R allenk/GpuThermalGuard
```

Provenance 驗證不能取代惡意程式掃描；專案自己的憑證也不是 Windows 替我們擔保的發行者身分。Windows SmartScreen 對新下載的檔案仍可能警告；部分防毒軟體會標記任何把 DLL 載入其他行程的程式 —— overlay 正是這樣做的，這是設計，而且只在你按下熱鍵時發生。

## 貢獻與安全性

開發準則請見 [CONTRIBUTING.md](CONTRIBUTING.md)。涉及安全性的問題請依 [SECURITY.md](SECURITY.md) 私下回報。

## 作者

**AllenK (kwyshell)** — [GitHub](https://github.com/allenk) · [Medium](https://medium.com/@allenkuo)

## 授權

GpuThermalGuard 採用 [MIT License](LICENSE)。第三方元件保留各自的授權：WTL（Microsoft Public License）、NVIDIA NVML header（NVIDIA 原始聲明）、darkmodelib（Mozilla Public License 2.0，部分程式碼為 MIT）、Dear ImGui（MIT）、Splice（MIT）與 QR Code generator library（MIT）。詳見 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
