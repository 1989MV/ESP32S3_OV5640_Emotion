# ESP32-S3 + OV5640 板端独立表情识别版（ESP-IDF + TFLite Micro + ESP-NN）

在采样统计版（`../OV5640_Emotion_10s_Stats/`，浏览器跑模型）之后，按「**A 路线**」重做的版本：

- **模型跑在板子上**（ESP32-S3，双 int8 模型：人脸检测 BlazeFace 128×128 + 表情分类 pupil 48×48），
  用乐鑫 `esp-tflite-micro` + `esp-nn`（ESP32-S3 SIMD 汇编加速）执行，**不打开浏览器也照常每 10 秒采样一次**。
- 网页只做**统计展示 + 最新画面展示 + 固件更新**，不再负责识别。
- 串口仍每 10 秒打印一行 `EMO:xx,NAME,0.xx`，格式与旧版一致。
- 统计仍存在 ESP32 NVS（命名空间 `emostat2`），断电不丢，每天清零，`NONE` 不计入。
- 网页「设备状态」与 `/status` 额外给出 **TF 卡储存使用情况**（总容量 / 已用 / 剩余 / 占比；未插卡显示「未插卡 / 挂载失败」）。
- Wi-Fi 支持两个（`standalone-1.2` 起）：`standalone-1.3` 起 `WiFi-A` 优先、`WiFi-B` 次之，两个都失败才切热点模式。
- **TF 卡自动存储 + 网页文件管理**（`standalone-1.3` 起）：每次采样存图 + 写当日明细 CSV、跨天归档汇总、固件自动备份到卡、`/sdcard/models/*.tflite` 外置模型开机加载、网页可浏览 / 下载 / 上传卡内文件（`/sd/list`、`/sd/file`、`/sd/upload`）。

> 为什么换 Arduino 不行：B 路线（Arduino + TFLite Micro，无 esp-nn）实测 BlazeFace 约 **18.8 秒/帧**、pupil 约 **4.2 秒/帧**，
> 10 秒采样一次根本跑不完，因此改用 ESP-IDF 工程。本版实测 **人脸 ~435 ms + 表情 ~48 ms + 预处理 ~73 ms ≈ 0.55~0.6 秒/次**。

## 实测性能（ESP32-S3-WROOM-1-N16R8 CAM，240 MHz，8MB OPI PSRAM）

| 项目 | 实测值 |
|---|---|
| 肤色/人脸检测 Invoke（BlazeFace 128×128 int8） | 432 ~ 444 ms |
| 表情分类 Invoke（48×48 灰度 int8） | 47 ~ 50 ms |
| 图像预处理（RGB565→128×128 归一化 + 人脸外扩裁 48×48 灰度） | 72 ~ 75 ms |
| 单次采样总耗时 | 约 540 ~ 600 ms |
| 采样周期 | 10 秒 1 次（剩余时间休眠等待，不空转 `g_otaBusy` 时跳过本轮） |
| 模型 arena（PSRAM） | 人脸 468,256 / 1,536 KB，表情 62,008 / 384 KB |
| 空闲内部堆 / PSRAM 剩余 | 约 5.92 MB / 约 5.78 MB |
| 芯片温度（连续运行） | 41 → 53 ℃（芯片 die 温度，非室温） |
| TF 卡（32GB FAT32，SDMMC 1-bit 20MHz） | 挂载 41 ms；卡容量 29,508 MB，FAT 总 29,491 MB（≈30.92 GB 字节值） |
| 固件大小 | 约 1.61 MB（1,685,840 B，app 分区 3 MB） |

## TF 卡（`standalone-1.1` 起）

- 引脚：**SDMMC 1-bit，CLK=GPIO39、CMD=GPIO38、D0=GPIO40**（与摄像头 4~18 引脚无冲突，来自 `OV5640_Cam_SD_CommTest` 已验证的接法）。
- 上电在 Wi-Fi/HTTP 启动之后挂载一次到 `/sdcard`（FAT32，不格式化：`format_if_mount_failed=false`），串口打印：
  `[SD] TF 卡已挂载（42 ms）：容量 29508 MB，FAT 总 29491 MB，已用 2 MB，剩余 29489 MB`；
  未插卡 / 非 FAT32 / 接触不良时打印 `[SD] TF 卡未挂载（...）`，其余功能不受影响，`/status` 里 `sdOk=0`。
- `/status`（两个端口都有）返回 `sdOk / sdTotal / sdUsed / sdFree / sdPct / sdCardMB`，容量单位为字节，
  由 `esp_vfs_fat_info("/sdcard", &total, &free)` 读取；为避免频繁访问卡，**查询节流 3 秒**。
- 网页「设备状态」卡片最后一行显示已用 / 总量 / 百分比 / 剩余及占用进度条；`sdOk=0` 时显示「未插卡 / 挂载失败」。
- 排障：挂载失败时先确认卡是 FAT32、卡已插紧、断电插拔。

### 卡上目录结构与自动存储（`standalone-1.3` 起）

```
/sdcard/
├─ emo/YYYYMMDD.csv                    当日采样明细（每次采样追加一行；UTF-8 BOM + 表头，可直接 Excel 打开）
├─ emo/YYYYMMDD/HH/HHMMSS_sssss.jpg    每次采样图（QVGA JPEG 80 质量，约 7~12 KB；按天/小时分目录）
├─ emo/archive/YYYYMMDD_summary.csv    跨天归档的当日汇总（日期、total、各表情次数、归档时间）
├─ backup/fw_<版本>_<app槽>.bin        当前运行固件备份（如 fw_standalone-1.3_app0.bin，约 1.69 MB）
├─ models/face.tflite                  外置人脸检测模型（存在且校验通过则开机优先使用）
└─ models/emotion.tflite               外置表情分类模型（同上）
```

- **采样明细 CSV** 列：`seq,date,time,epoch,code,label,score,face,faces,faceMs,emoMs,prepMs,totalMs,temp,img`
  （`img` 为采样图相对路径；未校时 `time` 为 `-`、`epoch` 只是开机秒数，`img` 文件名以 `T` 开头）。
- **采样图保留**：默认保留最近 **30 天**（`SD_KEEP_IMAGE_DAYS`，`main.cpp` 6.5 节可改）；开机与跨天时自动删除更早的日期目录（CSV / 归档不受影响）。
  按 10 秒 1 张估算：约 8,640 张/天、60 MB/天，30 天约 1.8 GB。
- **跨天归档**：`stats_ensure_day()` 在 NVS 清零前调用 `sd_archive_day(旧日期)` 写汇总文件（NTP 校时或网页 `?d=` 触发跨天都会归档）；归档时间未校时写 `-`。
- **外置模型**：`sd_begin()` 后调用 `tflm_upgrade_from_sd()`：若 `/sdcard/models/face.tflite`（BlazeFace int8 128×128，201,648 B）或 `emotion.tflite`（pupil int8 48×48，120,512 B）存在，先做 FlatBuffer 校验 + 输入字节数校验，通过则替换内置模型（串口 `[MODEL] face 使用 SD 外置模型 …`），失败/损坏自动回退内置模型（`[MODEL] … 校验失败，回退内置模型`）。原始文件在工程 `models/` 目录。
- **固件备份**：`sd_bg_task` 后台把当前运行分区的固件（`esp_image_verify` 得到 `image_len`）写到 `backup/fw_<版本>_<app槽>.bin`；同名同大小已存在则跳过（不每次开机重复写卡）。可用网页下载；回滚时用 esptool 写回 `0x10000`。
- **长文件名**：必须在 `sdkconfig` / `sdkconfig.defaults` 开启 `CONFIG_FATFS_LFN_HEAP=y` + `CONFIG_FATFS_MAX_LFN=255`（原默认 `LFN_NONE` 只支持 8.3，写 `HHMMSS_00001.jpg` / `fw_*.bin` / `*.tflite` 会 `EINVAL`）。文件名请用 ASCII（英文/数字/`_`/`-`），中文名上传会被拒。
- 卡必须是 FAT32（exFAT 不支持）；所有写卡失败只打日志/跳过，不影响识别与 NVS 统计。

## 识别规则（与旧版一致之处与差异）

- 每 10 秒取 1 帧（QVGA 320×240 RGB565，`fb_count=2`，`CAMERA_GRAB_LATEST`）。
- 板端流程：整帧双线性缩放到 128×128 归一化到 [-1,1] → BlazeFace 输出 cls/reg，按 896 个锚框解码 → sigmoid →
  阈值 0.5、NMS IoU 0.3、最小人脸边 24 px → 取**面积最大**的一张脸 → 外扩 1.1 倍裁 48×48 灰度 → 表情模型 7 分类
  → argmax 取最大项，映射到 8 类代号（见下表）。
- 代号表（**8 类，含 FEAR / DISGUST，没有 WINK**）：

| 代号 | 名称 | 含义 | 模型下标 |
|---|---|---|---|
| `00` | `NONE` | 未检测到人脸（不计入统计） | — |
| `01` | `NEUTRAL` | 平静 | 6 |
| `02` | `HAPPY` | 高兴 / 微笑 | 3 |
| `03` | `SAD` | 难过 | 4 |
| `04` | `ANGRY` | 生气 | 5 |
| `05` | `SURPRISED` | 惊讶 | 0 |
| `06` | `FEAR` | 害怕 | 1 |
| `07` | `DISGUST` | 厌恶 | 2 |

模型输出顺序为 `[surprise, fear, disgust, happy, sad, anger, neutral]`，代码里用 `PUPIL_TO_CODE[7] = {5,6,7,2,3,4,1}` 映射。

## 串口输出（115200 8N1）

上电日志（节选）：

```
Wi-Fi 已连接，请在浏览器打开: http://192.168.1.23（网关 192.168.1.1）
[HTTP] 数据通道已启动: :80（页面 / 图片 / 实时流 / OTA / status）
[HTTP] 控制通道已启动: :81（/status /reset；页面查询走这里，不被 /stream 阻塞）
[OTA] 网页固件更新已就绪：打开页面底部「固件更新」上传 .bin 即可
串口代号: 00=NONE 01=NEUTRAL 02=HAPPY 03=SAD 04=ANGRY 05=SURPRISED 06=FEAR 07=DISGUST
输出格式: EMO:02,HAPPY,0.93（每 10 秒采样 1 次，每次打印一行）
```

每 10 秒采样一次打印：

```
EMO:01,NEUTRAL,0.57
[SAM] faces=1 faceScore=0.71 box=(83,47)-(181,121)px faceMs=436 emoMs=48 prepMs=74 totalMs=595 | sur=0.25 fear=0.01 dis=0.01 hap=0.13 sad=0.02 ang=0.01 neu=0.57
```

- `EMO:` 行与旧版格式完全一致，可直接用旧的 Python 脚本解析。
- `[SAM]` 行给出人脸数、最高人脸得分、人脸框、各阶段耗时和 7 个表情原始概率（`sur fear dis hap sad ang neu`）。
- 未检出人脸时打印 `EMO:00,NONE,0.00` 与 `[SAM] faces=0 bestFaceScore=0.00 ...`，**不计入统计**，但 `none` 计数会累加（`/status` 里的 `none` 字段）。
- 其他日志标签：`[STATS]`（NVS 读写/跨天清零）、`[NTP]`（校时）、`[OTA]`（固件更新）、`[DIAG]`（网络诊断）。

## 统计规则

- NVS 命名空间 `emostat2`，键：`day`（YYYYMMDD 数值）、`total`（当日有效采样次数）、`c0..c7`（各代号次数，`c0` 恒 0）。
- 占比 `pct` 由次数现算，按 `total` 归一（不含 `NONE`）。
- **断电不丢**：每次采样后立即写回；上电 `stats_load()` 读回。
- **每天清零**：日期优先取 NTP（`CST-8`）日期；**当前测试网络内板子出不了公网（见下）**，此时日期来自网页请求参数 `?d=YYYYMMDD`：
  - 首次拿到日期（`day==0`）只认领日期、不清零（保留之前没日期时累计的样本）；
  - 之后若传入日期与已存日期不同 → 清零并写入新日期，串口打印 `[STATS] 日期 YYYYMMDD，当日统计已清零`。
  - 所以**只要每天有人打开一次页面（或请求一次 `/status?d=当天日期`），跨天就会自动清零**；页面没开时统计会继续累加到旧日期，直到下次带新日期的请求。
- 页面「清空统计」→ `GET :81/reset?d=YYYYMMDD`，立即清零并写回 NVS。
- 旧版（浏览器识别版）用的是命名空间 `emostat`，本版是 `emostat2`，**两边统计互不相通**；OTA 互刷时 NVS 各自保留，切回旧版仍能看到旧版的统计。

## HTTP 接口

| 端口 | 路径 | 说明 |
|---|---|---|
| 80 | `/` | 展示网页（内嵌在固件里，单文件、无外网依赖） |
| 80 | `/status` | 与 `:81/status` 相同（方便只用 80 的脚本） |
| 80 | `/capture`、`/capture.jpg` | 最新一次采样的画面（JPEG，`Cache-Control: no-store`）；还没采样时现场抓一张 |
| 80 | `/download` | 同上，带 `Content-Disposition: attachment`，浏览器直接下载 |
| 80 | `/stream` | MJPEG 实时画面（约 4 fps），页面「实时画面」按钮用；会独占 :80 单任务服务，关掉页面即断开 |
| 80 | `/update`（POST） | 网页 OTA：请求体为整个 `.bin`，≤3 MB，写入另一个 OTA 槽并重启 |
| 80 | `/diag` | 触发一次网络诊断并把结果打到串口（`[DIAG]` 行），返回 `{"ok":true,"msg":"see serial log"}`；耗时约 8~10 秒 |
| 80 | `/sd/list?path=` | 列出 TF 卡目录（JSON；`path` 省略=根目录；先目录后文件；`{"ok":true,"path":"emo/20261229","entries":[{"name":"00","dir":1,"size":0,"mtime":...}]}`）；未插卡返回 `503 {"ok":false,"err":"sd not mounted"}` |
| 80 | `/sd/file?path=…[&dl=1]` | 查看/下载 TF 卡文件（按扩展名给 Content-Type，jpg→image/jpeg、csv→text/csv；`dl=1` 时 `Content-Disposition: attachment`）；路径只允许 `A-Za-z0-9._/-`，`..` 拒绝 |
| 80 | `/sd/upload?path=…`（POST） | 网页上传文件到 TF 卡（请求体为文件二进制，≤4 MB；先写 `*.uploading` 再改名；同路径覆盖；上传 `models/*.tflite` 后重启生效）；成功返回 `{"ok":true,"path":"models/face.tflite","size":201648}` |
| 81 | `/status?d=YYYYMMDD` | 查询最近结果、耗时、温度、内存、TF 卡容量、RSSI、统计（带 `d` 会触发跨天清零） |
| 81 | `/reset?d=YYYYMMDD` | 清空当日统计 |
| 81 | `/emo` | 已废弃，返回 `410 {"ok":false,"err":"deprecated: recognition runs on-board now; use /status"}` |

`/status` 返回示例（实测）：

```json
{"code":1,"label":"NEUTRAL","score":0.43,"events":2,"uptime":19,"none":0,"face":0.74,"faceMs":435,"emoMs":47,
 "sampleMs":593,"last":"-","age":4,"temp":50.2,"epoch":19,"heap":5911543,"psram":5769616,"rssi":-46,
 "mode":"STA","ver":"standalone-1.3","day":"20261229","total":62,"cnt":[0,29,12,11,2,7,0,1],
 "pct":[0.0,46.8,19.4,17.7,3.2,11.3,0.0,1.6],
 "sdOk":1,"sdTotal":30924587008,"sdUsed":180224,"sdFree":30924406784,"sdPct":0.0,"sdCardMB":29508}
```

| 字段 | 含义 |
|---|---|
| `code` / `label` / `score` | 最近一次采样的代号、英文名、置信度 |
| `events` | 本次开机以来的采样次数（含 NONE） |
| `none` | 本次开机以来未检出人脸的次数 |
| `face` | 最近一次最高人脸得分 |
| `faceMs` / `emoMs` / `sampleMs` | 最近一次人脸检测 / 表情分类 / 整次采样耗时（ms） |
| `last` | 最近一次 NTP 校时时间字符串，未校时或重启后为 `-` |
| `age` | 距最近一次采样的秒数 |
| `temp` | 芯片内部温度 ℃，读取失败为 `null` |
| `epoch` | `time()` 返回值；**未校时时约等于 uptime**（可据此判断 NTP 是否成功） |
| `heap` / `psram` / `rssi` / `mode` / `ver` | 空闲内部堆、空闲 PSRAM、Wi-Fi 信号、`STA`/`AP`、固件版本 |
| `day` / `total` / `cnt[8]` / `pct[8]` | 统计日期、有效采样数、各代号次数（下标 = 代号 0..7）、占比（%） |
| `sdOk` | TF 卡是否已挂载且容量读取成功（`0` 表示未插卡 / 非 FAT32 / 挂载失败） |
| `sdTotal` / `sdUsed` / `sdFree` | TF 卡 FAT 分区总容量 / 已用 / 剩余（字节；`sdUsed = sdTotal - sdFree`） |
| `sdPct` | TF 卡已用百分比（`sdUsed / sdTotal × 100`，保留 1 位小数） |
| `sdCardMB` | TF 卡物理容量（MB，来自卡 CSD；未插卡时为 `0`） |

Windows cmd 下的查询命令见 [`CMD状态查询命令.md`](CMD状态查询命令.md)。

## 编译与烧录

环境（已在 `tools/build.ps1` 里写死，换机器要改脚本顶部路径）：

- ESP-IDF **v5.5.7** 完整源码包：`D:\esp\full\esp-idf-v5.5.7`
- 工具链/venv：`D:\esp\espressif`（`xtensa-esp-elf esp-14.4.0_20261030`、cmake 3.30.2、ninja 1.12.1、`python_env\idf5.5_py3.11_env`、`esp-rom-elfs 20260528`）
- 组件随工程携带（`components/`，已删 `idf_component.yml`）：`esp-tflite-micro 1.4.4`、`esp-nn 1.6.0`、`esp32-camera 2.2.0`、`esp_jpeg 1.3.2`
  - `esp-tflite-micro/CMakeLists.txt` 已加 `esp-nn` 依赖；`esp32-camera/CMakeLists.txt` 已加 `esp_jpeg` 依赖
  - `sdkconfig` / `sdkconfig.defaults` 里 `CONFIG_ESP_TFLITE_MICRO_USE_ESP_NN=y` → 编译带 `-DESP_NN`，走 esp-nn 加速

打包 / 烧录（PowerShell，在 `OV5640_Emotion_Standalone` 目录）：

```powershell
# 只编译
.\tools\build.ps1
# 编译并全量烧录（bootloader + 分区表 + otadata + app）到 COM6
.\tools\build.ps1 -Flash -Port COM6
# 只烧 app（改固件后最常用）
.\tools\build.ps1 -FlashApp -Port COM6
```

产物在 `build\ov5640_emotion_standalone.bin`（这就是网页 OTA 要上传的 `.bin`）。

### VS Code 任务（改代码后一键编译/烧录）

工程自带 `.vscode/tasks.json`，用 VS Code 打开工程后按 **`Ctrl+Shift+B`** 直接执行默认任务「固件：编译并烧录 App（COM6）」。
更多任务在 终端 → 运行任务…（`Ctrl+Shift+P` → `Tasks: Run Task`）里选：

| 任务 | 等价命令 |
|---|---|
| 固件：编译（只生成 bin） | `.\tools\build.ps1` |
| **固件：编译并烧录 App（COM6）**（默认，Ctrl+Shift+B） | `.\tools\build.ps1 -FlashApp -Port COM6` |
| 固件：全量烧录（COM6，含 bootloader/分区表/otadata） | `.\tools\build.ps1 -Flash -Port COM6` |
| 串口日志：COM6（Ctrl+C 结束） | `python tools\monitor.py COM6 0` |

- 串口号固定写的是 `COM6`，换口时改 `.vscode/tasks.json` 里对应任务 `args` 中的 `COM6` 即可。
- 「串口日志」任务使用 `D:\esp\espressif\python_env\idf5.5_py3.11_env\Scripts\python.exe`（自带 pyserial）；**运行前先关掉 Arduino IDE 的串口监视器等占用 COM6 的程序**，否则报 `PermissionError(13, '拒绝访问')`。
- 这些任务都通过 `powershell.exe -ExecutionPolicy Bypass -File tools\build.ps1` 调用，不依赖 VS Code 的 ESP-IDF 插件和系统 PATH。

- 分区表 `partitions.csv` 与旧 Arduino 方案的 `16M Flash (3MB APP/9.9MB FATFS)` 完全一致：
  `nvs@0x9000(20K)`、`otadata@0xe000(8K)`、`app0@0x10000(3M)`、`app1@0x310000(3M)`、`ffat@0x610000(9.875M)`、`coredump@0xff0000(64K)`。
  因此**旧版（10s_stats / 自检固件）与本版可以通过网页 `/update` 互相刷写**，NVS 不丢。
- 从 Arduino 旧固件切到本版：直接网页上传本工程 `build\ov5640_emotion_standalone.bin` 即可（已实测，1,568,208 B，约 10 秒传完并自动重启）……
  如果旧固件不在线或想彻底重刷，用 `-Flash` 走串口（bootloader 为 DIO 模式）。
- `main\secrets.h` 存 Wi-Fi 名称密码（本机文件，已被 `.gitignore` 忽略，**不要提交到仓库**）：`WIFI_SSID` / `WIFI_PASSWORD` 为第二优先网络，`WIFI_SSID2` / `WIFI_PASSWORD2` 为第一优先网络；模板见 `main\secrets.h.example`（复制为 `secrets.h` 填写即可；`secrets.h` 不存在时用占位值 `your-wifi-ssid` 编译）。
- 日志级别：`CONFIG_LOG_DEFAULT_LEVEL_INFO`（串口会打印多处启动信息，正式使用可改回 WARN 重新编译）。

## 网页（`main/index.html`，内嵌）

- 每 2 秒轮询 `http://<host>:81/status?d=<浏览器当天日期 YYYYMMDD>`，展示：今日有效采样数与日期、最近识别（表情图标 + 中文 + 置信度）、未检出人脸次数、
  芯片温度、7 类表情占比条、最新采样画面（`/capture.jpg?t=`，角标叠加最近表情与时间线 `age` 秒前、推理 ms）、
  实时画面按钮（`/stream`）、下载按钮（`/download`）、固件更新卡片（选 `.bin` → XHR POST `/update` → 进度条 → 等重启自动刷新）、
  清空统计（`/reset`）、设备状态（uptime / rssi / heap / psram / 耗时 / events / ver / 存储卡占用）。
- **存储卡文件卡片**（`standalone-1.3` 起）：面包屑目录导航 + 目录/文件表格（大小、修改时间）；图片/CSV 可「查看」新标签打开，任意文件可「下载」；支持「上传到当前目录」（≤4 MB，进度条，文件名限 ASCII）；`models/` 上传 `.tflite` 后会提示重启生效；未插卡时显示「读取存储卡失败（未插卡或卡未挂载）」。
- 页面与固件同源内嵌，不依赖 CDN，断外网也能打开（局域网内访问即可）。

## Wi-Fi 连接策略（`standalone-1.2` 起有两个；`1.3` 起 `WiFi-A` 优先）

- 候选列表在 `main/main.cpp` 第 1 节 `kWifiList[]`：`{WIFI_SSID2, WIFI_PASSWORD2}`（`WiFi-A`）→ `{WIFI_SSID, WIFI_PASSWORD}`（`WiFi-B`）；账号密码在 `main/secrets.h`，未配置留空自动跳过。
- 上电依次尝试：`WiFi-A`（10 秒超时）→ `WiFi-B`（10 秒超时）→ 都失败才切 AP 热点 `ESP32-OV5640`（密码 `12345678`，`192.168.4.1`）。
- 串口：`正在连接 Wi-Fi(1/2): WiFi-A` → `Wi-Fi 已连接(WiFi-A)，请在浏览器打开: http://192.168.1.50（网关 192.168.1.1）`；失败打印 `[WIFI] 连接 … 超时，换下一个`；都失败 `Wi-Fi 全部连接失败（含备用），已切换为热点模式…`。
- 实测：`WiFi-A` 热点能出公网 → `[NTP] 时间同步成功(ntp.aliyun.com)`，CSV 里是真实时间、图按真实小时分目录；若 `WiFi-A` 不在则连 `WiFi-B`（`192.168.1.23`，该 Wi-Fi 拦截板子公网 → NTP 失败、CSV 的 `time` 为 `-`，靠网页 `?d=` 兜底）。
- ⚠️ 设备连 `WiFi-A` 时，电脑/手机也要连 `WiFi-A` 热点才能打开 `http://192.168.1.50/`；连 `WiFi-B` 时地址是 `http://192.168.1.23/`。

## 已知限制 / 注意事项

1. **`WiFi-B` 网络拦截板子公网**（`/diag` 确诊；`WiFi-A` 热点正常）：
   - `[DIAG] default netif ip=192.168.1.23 gw=192.168.1.1 up=1` → 默认路由正常；网关可达；
   - `TCP 223.5.5.5:80 … sel=0`、`UDP DNS/NTP recv=-1 errno=11` → 公网出站被拦；同一 Wi-Fi 的电脑可正常访问。
   - 结论：不是固件问题，像是路由器/AP 对该设备的出站限制。用 `WiFi-A` 时 NTP 正常；用 `WiFi-B` 时 NTP 失败（`last="-"`、`epoch≈uptime`），每日清零依赖网页日期参数 `d=`。
2. 板子与电脑需在同一局域网（同一 Wi-Fi/热点）；若 10 秒连不上 `WiFi-A`、再 10 秒连不上 `WiFi-B`，才回落到 AP 模式（SSID `ESP32-OV5640`，密码 `12345678`），页面地址 `192.168.4.1`。
3. `/stream` 会独占 `:80`，期间 `/capture.jpg`、`/update`、`/`、`/sd/*` 可能无响应（状态查询走 `:81` 不受影响）；上传 OTA 或浏览卡文件前先关掉实时画面。
4. `/diag` 会顺序探测 3 个 TCP（各 2 秒）+ 2 个 UDP（各 3 秒），最长约 10 秒阻塞 `:80`，只在排查时用。
5. 识别精度受光照/角度影响，远景小脸（<24 px）会判为 NONE；表情为 7 类单脸 argmax，不做时序平滑。
6. 采样图每次 10 秒一张、约 60 MB/天；卡写满或写失败只静默跳过（NVS 统计不受影响）。默认保留 30 天旧图（`SD_KEEP_IMAGE_DAYS` 可调）。`/sd/upload` 最大 4 MB（固件 1.69 MB 可传）；上传文件名仅支持 ASCII。

## 文件

| 文件 | 说明 |
|---|---|
| `main/main.cpp` | 固件主程序（摄像头、预处理、TFLM 推理、统计、网页/接口、OTA、NTP、诊断、TF 卡存储与外置模型） |
| `main/index.html` | 内嵌展示网页 |
| `main/emotion_models.h` | 两个 int8 模型转成的 C 数组（`g_face_model_data` / `g_emotion_model_data`） |
| `main/secrets.h` | Wi-Fi 配置（不入库） |
| `main/CMakeLists.txt` | 组件依赖与内嵌网页 |
| `components/` | 随工程携带的 4 个组件（esp-tflite-micro / esp-nn / esp32-camera / esp_jpeg） |
| `partitions.csv` / `sdkconfig.defaults` | 分区表与默认配置 |
| `tools/build.ps1` | 一键编译 + 烧录脚本 |
| `tools/monitor.py` | 串口日志查看（默认 COM6 115200，可带端口/秒数参数） |
| `.vscode/tasks.json` | VS Code 任务（编译 / 编译并烧录 App / 全量烧录 / 串口日志） |
| `models/` | 原始 `.tflite` 模型（BlazeFace、pupil） |
| `CMD状态查询命令.md` | Windows cmd 查询命令手册 |
