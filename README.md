# Aiixi-clip

給 M5StickC Plus2 的獨立雙模式顯示韌體，靈感來自電子髮夾：把正在聽的歌、或喜歡的 GIF，秀在小螢幕上。

## 功能

- **GIF / 照片模式**：全螢幕播放 LittleFS `/media/` 裡的 `.gif`、`.jpg`。GIF 在裝置上即時解碼（AnimatedGIF），自動縮放填滿 240×135；照片每 10 秒自動換下一張。
- **音樂模式**：每 1 秒向 media_control 的 `/api/state` 抓目前播放，歌名／歌手、同步歌詞（目前一行高亮＋下一行）、底部進度條（輪詢間隔內本地插值）。
- **歌詞**：換歌時依序向 [LRCLIB](https://lrclib.net) → 網易雲音樂（NetEase）→ 酷狗（Kugou）查同步歌詞（LRC），以時長最接近的候選為準；都查不到就退回純文字歌詞（僅 LRCLIB 提供），再查不到顯示「沒有歌詞」。歌名太長時會單行跑馬燈捲動；間奏超過 5 秒時目前行改顯示「間奏 N 秒」倒數，下一行預覽保留。
- **中日文顯示**：用 M5GFX 內建 efont 字體，含假名的文字自動切日文字體，其餘用中文字體。
- **操作**：BtnA 短按切換模式（會記住）；BtnB 短按在 GIF 模式換下一張媒體、在音樂模式叫出媒體控制選單（播放／暫停、下一首、上一首、關閉——BtnB 移動選項、BtnA 確認，5 秒沒按自動關閉，指令經 media_control `/api/control/*` 送到手機）；BtnA 長按叫出 WiFi 選擇選單（BtnB 移動、BtnA 確認切換，5 秒沒按自動關閉，目前連線的 SSID 會標 ●）；BtnB 長按翻轉螢幕 180°（夾哪個方向都可以，會記住；也可在設定頁選「螢幕方向」）；開機時按住 BtnB 強制進入設定熱點。
- 右上角顯示電量百分比。

## 重要警告

刷這套韌體會**整套換掉裝置上的 Aiixi-toy**，TOTP、PIN、WiFi 設定都會消失。刷之前請先備份 TOTP 金鑰。想回去時重新刷 Aiixi-toy 即可。

## 建置與刷機

需要 [PlatformIO](https://platformio.org/)：

```sh
pio run                 # 建置
pio run -t upload       # USB 刷機
pio device monitor      # 看 log（115200）
```

第一次刷機因為 partition table 不同，建議先完整清除再刷：

```sh
pio run -t erase
pio run -t upload
```

## 第一次設定

1. 開機後如果沒有存過 WiFi（或連不上），裝置會開熱點 **Aiixi-clip**，螢幕也會提示。
2. 手機或電腦連上該熱點（密碼 `aiixi-clip`），開 `http://192.168.4.1`。
3. 填 WiFi（最多 5 組，依順序嘗試，SSID 留空表示不用該組；每組可選類型「一般」或「手機熱點」，見下）、media_control 位址（預設 `http://192.168.0.119:8080`）、金鑰（選填，media_control 有設密碼才需要）、WebUI 密碼（選填，見下）、亮度、螢幕方向（正常／翻轉 180°），儲存後自動重新開機。
4. 之後設定頁在裝置的區網 IP 上，也可用 mDNS 名稱 `http://aiixi-clip.local`（裝置 hostname 也是 `aiixi-clip`），上傳檔案和改設定都在同一頁。

## 多組 WiFi 與手機熱點

設定頁可填最多 5 組 WiFi，開機與斷線重連時依順序逐組嘗試（每組 15 秒）。每組可標記類型：

- **一般**（家裡、公司等）：media_control 用設定裡的位址。
- **手機熱點**：media_control 改連手機本身（熱點的 gateway IP，port 沿用 media_control 位址裡的 port，沒寫就用 8080），所以出門只要手機開熱點、media_control 照常跑著，音樂模式就能用，不用改任何設定。

也可以在裝置上 **BtnA 長按**叫出 WiFi 選擇選單，手動切換到任一組已設定的 WiFi（切換失敗會自動連回原本那組）。舊版韌體存的家裡／熱點兩組設定會自動遷移成前兩組，不用重填。

注意：ESP32 只支援 2.4GHz，手機熱點要開 2.4GHz 相容模式（Android 在熱點設定選 2.4GHz 或「相容性最大化」；只開 5GHz 會連不上）。熱點＋螢幕常開都很耗電，留意手機與裝置電量。

## WebUI 密碼

設定頁可設 WebUI 密碼；設了之後所有頁面（設定、上傳、刪除檔案）都要 HTTP Basic Auth，帳號固定 `admin`、密碼就是設定的那組。留空表示不設密碼（預設）。注意：忘記密碼時連設定熱點（開機按住 BtnB）進去也要密碼，沒有後門——只能 `pio run -t erase` 完整清除後重新刷機、重設所有設定（LittleFS 裡的 GIF／照片也會一併消失，先自行備份）。

## 上傳 GIF / 照片

在設定頁選檔案上傳即可，支援 `.gif`、`.jpg`、`.jpeg`。LittleFS 空間約 3.7MB。

- GIF 建議先縮到寬 240px 左右，檔案小、解碼快；太大的 GIF（寬超過 480px）可能解不開。
- 照片只支援 baseline JPEG，progressive JPEG 會顯示開啟失敗。
- 檔名會自動清掉特殊字元，中文檔名會變成底線，建議用英文檔名。

## media_control 需求

音樂模式需要手機（或任何裝置）上跑著 media_control 服務，且與 M5Stick 在同一個區網。韌體讀 `GET {位址}/api/state?artwork=0`（要求省略 base64 封面，舊版 media_control 會忽略這個參數、照樣回完整內容，韌體串流解析吃得下），取正在播放的 session（沒有就取第一個），用它的 `title`、`artist`、`album`、`durationMs`、`positionMs`、`isPlaying` 欄位。連不到或沒有播放時螢幕會顯示狀態文字。

## 已知限制

- 歌詞查詢（LRCLIB／NetEase／Kugou）是 HTTPS 且**不驗證憑證**（裝置沒有根憑證庫）；NetEase 與 Kugou 是非官方公開 endpoint，可能隨時改版失效。
- 換歌查歌詞時會短暫阻塞幾秒，畫面先更新歌名，歌詞查到再補上。
- GIF 透明像素畫成黑色；部分幀 GIF 是疊在上一幀上畫的，極少數 GIF 可能有殘影。
- 音樂模式需要連得到 media_control：家裡區網或手機熱點擇一（GIF 模式不受影響）。
- 電池續航以小時計，WiFi＋螢幕常開很耗電，建議插電當桌上小螢幕，或短時間別著玩。
- PSRAM 已啟用（`BOARD_HAS_PSRAM`），照片解碼緩衝優先放 PSRAM；若實機開機異常，可拿掉 `platformio.ini` 裡該旗標重刷。

## Partition 配置（8MB）

| 分區 | 大小 | 用途 |
|---|---|---|
| nvs | 20KB | 設定與模式 |
| app0 | 約 4.19MB | 韌體本體（繁中＋日文字體約佔 2.7MB，所以不用 OTA 雙槽） |
| spiffs (LittleFS) | 約 3.7MB | GIF / 照片 |
| coredump | 64KB | 崩潰紀錄 |
