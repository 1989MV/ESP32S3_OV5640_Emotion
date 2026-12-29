# ESP32-S3 板端独立表情识别版 — cmd 状态查询命令手册

适用固件：`OV5640_Emotion_Standalone`（板端 TFLite Micro + ESP-NN 自行识别，每 10 秒采样 1 次，网页仅展示；`standalone-1.3` 起带 TF 卡自动存储与网页文件管理）
设备地址：**以串口启动日志打印的实际 IP 为准**（`Wi-Fi 已连接(<ssid>)，请在浏览器打开: http://…`）
- 连 `WiFi-A` 热点（`1.3` 起优先尝试）：`192.168.1.50`（电脑/手机也要连 `WiFi-A` 热点）
- 连 `WiFi-B`：`192.168.1.23`
- 都连不上回落热点 `ESP32-OV5640`（密码 `12345678`）：`192.168.4.1`

> 下文命令统一写 `192.168.1.23`，实际以设备当前 IP 为准；连 `WiFi-A` 时把 `192.168.1.23` 换成 `192.168.1.50` 即可（cmd 里可用 `set HOST=192.168.1.50` 后写 `%HOST%`）。

编写日期：2026-12-29（`standalone-1.3` 修订）

---

## 0. 前置说明

- 在 Windows 上按 `Win+R` 输入 `cmd` 回车，或在开始菜单搜索「命令提示符」。
- 以下命令均可在 cmd 中直接运行，无需安装额外软件（`curl.exe` 为 Windows 10/11 自带）。
- 本机端口分工：
  - `:80`：网页 `/`、最新画面 `/capture` `/capture.jpg`、下载 `/download`、实时流 `/stream`、固件更新 `/update`、`/status`、网络诊断 `/diag`、**存储卡文件 `/sd/list` `/sd/file` `/sd/upload`**
  - `:81`：控制与查询 `/status`、清空统计 `/reset`；`/emo` 已废弃（返回 410）
- 板子与电脑需在同一网络（连 `WiFi-A` 时 `192.168.1.x`，连 `WiFi-B` 时 `192.168.1.x`）；本版板子**不依赖浏览器**，关掉网页也会继续每 10 秒采样、写统计、写 TF 卡、打印串口。

---

## 1. 网络连通性

| 命令 | 功能 |
| --- | --- |
| `ping 192.168.1.23` | 发 4 个 ICMP 包，看板子是否在线、延迟多少 |
| `ping -t 192.168.1.23` | 持续 ping，观察是否掉线、丢包；按 `Ctrl+C` 停止并看统计 |
| `ping -n 10 192.168.1.23` | 连发 10 个包 |
| `arp -a \| findstr 192.168.1.23` | 查 ARP 表，看板子的 MAC 地址（同网段通信正常时才出现） |
| `tracert -d 192.168.1.23` | 看路由路径；同一局域网一般 1 跳直达 |
| `ipconfig \| findstr /i "IPv4"` | 查电脑本机 IP，确认是同一网段（`WiFi-B` 下电脑实测 192.168.1.100） |

> 连 `WiFi-A` 时把上面的 `192.168.1.23` 换成 `192.168.1.50`；`ping` 不通不代表服务挂了：个别路由器/防火墙会禁 ICMP，优先看下一节的 HTTP 查询和端口探测。

---

## 2. 设备状态 / 温度 / 统计（核心命令）

### 2.1 查询状态（只读，最常用）

```bat
curl "http://192.168.1.23:81/status?d=20261229"
```

返回 JSON 示例（2026-12-29，`standalone-1.3` 实测）：

```json
{"code":1,"label":"NEUTRAL","score":0.43,"events":2,"uptime":19,"none":0,"face":0.74,"faceMs":435,"emoMs":47,
 "sampleMs":593,"last":"-","age":4,"temp":50.2,"epoch":19,"heap":5911543,"psram":5769616,"rssi":-46,"mode":"STA",
 "ver":"standalone-1.3","day":"20261229","total":62,"cnt":[0,29,12,11,2,7,0,1],"pct":[0.0,46.8,19.4,17.7,3.2,11.3,0.0,1.6],
 "sdOk":1,"sdTotal":30924587008,"sdUsed":180224,"sdFree":30924406784,"sdPct":0.0,"sdCardMB":29508}
```

字段说明：

| 字段 | 含义 |
| --- | --- |
| `code` / `label` / `score` | 最近一次采样的表情代号、英文名、置信度 |
| `events` | 本次开机以来的采样次数（含未检出人脸） |
| `none` | 本次开机以来未检出人脸（NONE）的次数，不计入统计 |
| `face` | 最近一次最高人脸得分（BlazeFace，阈值 0.5） |
| `faceMs` / `emoMs` / `sampleMs` | 最近一次人脸检测 / 表情分类 / 整次采样耗时（ms） |
| `last` / `age` | 最近一次 NTP 校时时间（未校时为 `-`）；`age` 为距最近一次采样的秒数 |
| `temp` | ESP32-S3 芯片内部温度（℃），不是室温；读取失败为 `null` |
| `epoch` | `time()` 返回值；**未校时时约等于 uptime**，据此可判断 NTP 是否成功 |
| `ver` | 固件版本（当前 `standalone-1.3`） |
| `sdOk` | TF 卡是否挂载成功（`1` 正常，`0` 未插卡 / 非 FAT32 / 挂载失败） |
| `sdTotal` / `sdUsed` / `sdFree` | TF 卡 FAT 分区总容量 / 已用 / 剩余（**字节**，含固件备份、采样图、CSV） |
| `sdPct` | TF 卡已用百分比（`sdUsed / sdTotal × 100`，保留 1 位小数） |
| `sdCardMB` | TF 卡物理容量（MB，来自读出的卡信息；未插卡为 `0`） |
| `uptime` | 本次开机已运行秒数 |
| `day` | 统计所属日期（`YYYYMMDD`） |
| `total` | 当日有效采样次数（不含 `NONE`） |
| `cnt[8]` | 当日各代号次数，下标 0~7 依次为 NONE / NEUTRAL / HAPPY / SAD / ANGRY / SURPRISED / FEAR / DISGUST |
| `pct[8]` | 各代号占比（%），按 `total` 计算（`NONE` 恒 0） |
| `heap` / `psram` / `rssi` / `mode` | 空闲内部堆、空闲 PSRAM、Wi-Fi 信号强度、`STA`/`AP` 模式 |

### 2.2 参数与常用变体

- `?d=YYYYMMDD`：由电脑当天日期指定统计归属日。**跨天（日期变化）时板子会先把前一天的统计写入 TF 卡归档，再清零当日统计**；
  **不要填错日期**，否则 `/status` 会认为跨天并清零当日统计（旧的统计会归档到 `emo/archive/<旧日期>_summary.csv`）。
- `-s`：静默模式，不显示进度条，只输出 JSON。
- `-m 3`：3 秒超时，板子掉线时命令不会长时间卡住。
- `-v`：显示请求/响应头，排查连不上时用。

```bat
curl -s "http://192.168.1.23:81/status?d=20261229"                       :: 只输出 JSON
curl -m 3 "http://192.168.1.23:81/status?d=20261229"                     :: 3 秒超时
curl -s "http://192.168.1.23:81/status?d=20261229" | findstr temp        :: 只看含 temp 的行
curl -s "http://192.168.1.23:81/status?d=20261229" | findstr sd          :: 只看 TF 卡一行（sdOk/sdTotal/sdUsed/...）
powershell -Command "$j=Invoke-RestMethod 'http://192.168.1.23:81/status?d=20261229'; if($j.sdOk){ 'TF卡: 已用 {0:N1} MB / 共 {1:N1} MB（{2}%）' -f ($j.sdUsed/1MB),($j.sdTotal/1MB),$j.sdPct } else { 'TF卡未挂载' }"   :: 换算成 MB 看卡容量
curl -s "http://192.168.1.23/status?d=20261229"                          :: :80 也提供同样的 /status
powershell -Command "(Invoke-RestMethod 'http://192.168.1.23:81/status?d=20261229') | Format-List"   :: 竖排展示
powershell -Command "$j=Invoke-RestMethod 'http://192.168.1.23:81/status?d=20261229'; '温度='+$j.temp+'℃  有效采样='+$j.total+'  人脸检测='+$j.faceMs+'ms  表情='+$j.emoMs+'ms'"   :: 只取几项
```

### 2.3 连续监测温度 / 耗时

```bat
:: 每 5 秒读 1 次，共 20 次（约 100 秒）：温度 + 推理耗时
powershell -Command "1..20 | % { $j=Invoke-RestMethod 'http://192.168.1.23:81/status?d=20261229'; ''+$j.temp+'℃ face='+$j.faceMs+'ms emo='+$j.emoMs+'ms total='+$j.sampleMs+'ms'; Start-Sleep 5 }"
```

```bat
:: 每 10 秒把整条状态 JSON 追加写入文件 status_log.txt（每行一条），共 100 次，按 Ctrl+C 可提前停止
powershell -Command "1..100 | % { (Invoke-WebRequest 'http://192.168.1.23:81/status?d=20261229').Content | Out-File -Append -Encoding utf8 status_log.txt; Start-Sleep 10 }"
```

---

## 3. 画面 / 诊断 / 升级

| 命令 | 功能 |
| --- | --- |
| `curl -o cap.jpg "http://192.168.1.23/capture.jpg"` | 下载最新一次采样的画面（JPEG）；尚未采样时会现场抓一张 |
| `curl -o OV5640_photo.jpg "http://192.168.1.23/download"` | 同 `/capture.jpg`（响应头带 `Content-Disposition: attachment`） |
| `curl -s -o /dev/null -m 3 "http://192.168.1.23/stream"` | MJPEG 实时流（约 4 fps）；**会独占 `:80` 单任务服务**，建议用浏览器打开 `http://192.168.1.23/` 点「实时画面」看，不用 curl |
| `curl -m 15 "http://192.168.1.23/diag"` | 触发一次网络诊断，结果打在串口 `[DIAG]` 行（约 10 秒内不要重复调） |
| `curl -X POST --data-binary "@ov5640_emotion_standalone.bin" -H "Content-Type: application/octet-stream" "http://192.168.1.23/update"` | 网页 OTA：上传固件（≤3MB），成功返回 `{"ok":true,"size":N}` 后设备自动重启 |
| `curl "http://192.168.1.23:81/emo"` | 已废弃，返回 `410 {"ok":false,"err":"deprecated: recognition runs on-board now; use /status"}` |

> 上传固件前请确保没有别的浏览器开着 `/stream` 实时画面；上传完成后设备重启期间不要断电。

---

## 3.5 存储卡文件接口（`standalone-1.3` 新增，仅 `:80`）

卡上自动生成/维护的内容（`/sdcard` 即 TF 卡根目录，大小写不敏感）：

```text
/emo/YYYYMMDD.csv                       当日采样明细（UTF-8 BOM 表头，一行一次采样，每次采样追加）
/emo/YYYYMMDD/HH/HHMMSS_sssss.jpg       采样图（真实时间时 HH=0~23；未校时用 T+uptime 秒数，如 T000005_00001.jpg）
/emo/archive/YYYYMMDD_summary.csv       跨天归档：date,total,NEUTRAL,HAPPY,SAD,ANGRY,SURPRISED,FEAR,DISGUST,archive_time
/backup/fw_<版本>_<槽>.bin              当前运行固件自动备份（如 fw_standalone-1.3_app0.bin，约 1.69 MB，已存在同大小则跳过）
/models/face.tflite、emotion.tflite     外置模型（可选）：存在且校验通过则开机替换内置模型，失败自动回退内置
```

CSV 列：`seq,date,time,epoch,code,label,score,face,faces,faceMs,emoMs,prepMs,totalMs,temp,img`；`img` 为图的相对路径（如 `emo/20261229/00/T000005_00001.jpg`）。采样图默认保留 30 天（`SD_KEEP_IMAGE_DAYS`），过期图在开机和跨天归档后自动删除，CSV 与归档不动。

| 命令 | 功能 |
| --- | --- |
| `curl -s "http://192.168.1.23/sd/list"` | 列出卡根目录（JSON，先目录后文件） |
| `curl -s "http://192.168.1.23/sd/list?path=emo"` | 列出 `emo` 目录；返回 `{"ok":true,"path":"emo","entries":[{"name":"20261229","dir":1,"size":0,"mtime":...}, ...]}` |
| `curl -s "http://192.168.1.23/sd/list?path=emo/archive"` | 列出归档目录（看 `YYYYMMDD_summary.csv`） |
| `curl -o 0001.jpg "http://192.168.1.23/sd/file?path=emo/20261229/00/T000005_00001.jpg"` | 查看/下载采样图（`Content-Type: image/jpeg`） |
| `curl -o T000005.jpg -D - "http://192.168.1.23/sd/file?path=emo/20261229/00/T000005_00001.jpg&dl=1"` | 带 `dl=1` 强制作为附件下载（响应头带 `Content-Disposition: attachment; filename="T000005_00001.jpg"`） |
| `curl -s "http://192.168.1.23/sd/file?path=emo/20261229.csv"` | 直接看当日明细 CSV（`text/csv; charset=utf-8`） |
| `curl -s "http://192.168.1.23/sd/file?path=backup/fw_standalone-1.3_app0.bin" -o fw_backup.bin` | 下载卡上的固件备份（可再用 `/update` 刷回） |
| `curl -X POST --data-binary "@models\face.tflite" "http://192.168.1.23/sd/upload?path=models/face.tflite"` | 上传外置模型（请求体为文件二进制，≤4 MB，同路径覆盖；成功返回 `{"ok":true,"path":"models/face.tflite","size":201648}`），**重启后生效** |
| `curl -s "http://192.168.1.23/sd/list?path=..%2Fetc"` | 非法路径测试：返回 `{"ok":false,"err":"bad path"}`（只允许 `A-Za-z0-9._/-`，禁止 `..`） |

- 路径都是相对卡根目录，不带 `/sdcard` 前缀；省略 `path` = 根目录。
- 未插卡/挂载失败时 `/sd/list`、`/sd/file` 返回 `503 {"ok":false,"err":"sd not mounted"}`。
- `/sd/upload` 的文件名请用纯 ASCII（网页上传框会拒绝中文/空格以外的不可打印字符；长文件名已开启 LFN，最长 255）。
- 网页里另有「存储卡文件」卡片，功能等价，点选即可：进入目录、查看图片/CSV、下载、上传到当前目录、回根目录。
- 以上接口都在 `:80`，与 `/stream` 互斥：正在看实时画面时请先关掉再访问 `/sd/*`。

---

## 4. 端口与网页服务

| 命令 | 功能 |
| --- | --- |
| `powershell -Command "Test-NetConnection 192.168.1.23 -Port 80"` | 探测 80 端口（网页/图片/视频流/OTA/存储卡文件）是否开放；`TcpTestSucceeded : True` 为通 |
| `powershell -Command "Test-NetConnection 192.168.1.23 -Port 81"` | 探测 81 端口（状态/控制）是否开放 |
| `curl -I "http://192.168.1.23/"` | 只取 HTTP 响应头，返回 `HTTP/1.1 200 OK` 说明网页服务正常 |
| `curl -s "http://192.168.1.23/" > page.html` | 把首页 HTML 保存到文件检查（约 25 KB） |
| `start http://192.168.1.23/` | 用默认浏览器打开设备网页 |

---

## 5. 注意事项（避免误操作）

1. **只用 `/status` 做查询**，它是只读的。
2. `/reset` 会清空当日统计（不重启、不删别的），不要拿来做连通测试：
   - `http://192.168.1.23:81/reset?d=20261229`（清空当日统计并写回 NVS）
3. **不要用 curl 访问 `http://192.168.1.23/stream`**：这是 MJPEG 长连接，会一直占用 `:80` 的单任务 HTTP 服务，导致首页、抓拍、`/diag`、OTA、`/sd/*` 暂时无响应，直到连接断开；状态查询走 `:81` 不受影响。
4. 设备只有一个 Wi-Fi 连接，多人同时开实时画面容易抢带宽、加剧发热；日常查看统计用网页或 `:81`。
5. `/status`、`/reset` 返回头带 `Access-Control-Allow-Origin: *`，可被网页跨端口调用。
6. 本版代号是 **8 类（含 06 FEAR / 07 DISGUST，没有 WINK）**，`cnt`/`pct` 数组长度为 8，旧脚本按 7 个解析会漏最后两项。
7. 网页每 2 秒刷一次 `/status?d=电脑当天日期`；用 cmd 查的时候建议也带当天的 `d=`，避免把统计日期带到别的天。**用 `d=` 传错日期同样会触发跨天归档+清零**。
8. `sd*` 字段是 FAT 分区的容量/剩余，内部按 3 秒节流刷新；`sdOk=0` 表示未插卡、卡不是 FAT32 或挂载失败，识别与统计仍照常，只是不写卡。
9. `1.3` 起固件会往卡里写：每次采样的图 + CSV、归档、`backup/` 固件备份（约 1.69 MB 一份）、`models/` 外置模型。删卡上文件不影响板端 NVS 统计，但**当日 CSV 是追加写**，删掉会从新表头重新开始。
10. 网页上传 `.tflite` 到 `models/` 后必须**重启设备**才加载；校验失败的模型不会生效（串口 `[MODEL] … 回退内置模型`）。固件备份文件不要乱删，删了下次开机自动重做。

---

## 6. 常见现象排查

| 现象 | 可能原因 / 处理 |
| --- | --- |
| `curl` 报 `Failed to connect` / `Connection refused` | 板子没上电或不在同一网络；先 `ping`、看串口打印的实际 IP（`WiFi-A` 优先 → 多为 `192.168.1.50`，此时电脑必须也连 `WiFi-A` 热点） |
| 电脑连 `WiFi-B` 但板子连上了 `WiFi-A` | 板子 `1.3` 起 `WiFi-A` 优先；电脑切到 `WiFi-A` 热点访问 `192.168.1.50`，或临时关闭 `WiFi-A` 让板子走 `WiFi-B` |
| `curl` 超时（无响应） | 电脑与板子跨网段/被防火墙拦；或 `:80` 正被 `/stream` 占满导致页面与 `/sd/*` 无响应（`:81/status` 仍可查） |
| `ping` 通但 HTTP 不通 | 用 `Test-NetConnection ... -Port 81` 确认端口；检查路由器是否开启了 AP 隔离 |
| `temp` 为 `null` | 芯片温度传感器读取失败，重试一次；不影响识别与统计 |
| `last` 为 `-`、`epoch` 约等于 `uptime` | NTP 没同步上。连 `WiFi-B` 时它拦截板子公网出站（见 `/diag`），属环境问题；连 `WiFi-A` 时可正常校时（日志 `[NTP] 时间同步成功`），此时 CSV 用真实时间、图按真实小时分 `HH`；连 `WiFi-B` 时 CSV 的 `time` 列为 `-`、图名 `T%06lu`（uptime） |
| 返回里 `total` 变 0 | 传入了错误的 `d=` 日期触发了跨天清零（旧数据已归档到 `emo/archive/<旧日期>_summary.csv`）；改用正确日期 |
| `sdOk` 为 0 / 页面显示「未插卡 / 挂载失败」 | 卡没插好、卡不是 FAT32（exFAT 本版不支持）、或串口打印了 `[SD] TF 卡未挂载（...）`；断电重新插卡后重启，看串口 `[SD]` 行 |
| `/sd/list` 返回 `{"ok":false,"err":"sd not mounted"}` | 同上；顺手看 `/status` 的 `sdOk` |
| `/sd/file` 返回 `{"ok":false,"err":"file not found"}` | 路径写错或文件已过期被清理（采样图默认保留 30 天）；先 `/sd/list?path=…` 看实际名字（FAT 短名可能全大写，如 `20261229.CSV`） |
| 上传 `.tflite` 成功但模型没变 | 需重启；若重启日志显示 `[MODEL] … 校验失败/输入尺寸不符，回退内置模型`，说明文件不是对应模型，传回正确的 `models/face.tflite`（201,648 B）或 `models/emotion.tflite`（120,512 B） |
| 上传大文件失败或进度卡住 | `/sd/upload` 上限 4 MB；上传期间不要同时看 `/stream`；文件名避免中文 |
| 页面「未检出人脸」一直涨 | 摄像头画面对不到人脸、光线太暗、或人脸太小（<24 px）；可看 `/capture.jpg` 确认画面 |
| 状态里 `mode` 为 `AP` | `WiFi-A`、`WiFi-B` 各 10 秒都没连上，回落成热点 `ESP32-OV5640`（密码 12345678），地址 `192.168.4.1` |
| `/diag` 无响应 | 它在等 3 个 TCP（各 2 秒）+ 2 个 UDP（各 3 秒）超时，最多约 10 秒，等等再试 |

---

## 7. 命令速查（可直接复制）

```text
ping 192.168.1.23
ping -t 192.168.1.23
arp -a | findstr 192.168.1.23
tracert -d 192.168.1.23
ipconfig | findstr /i "IPv4"
curl "http://192.168.1.23:81/status?d=20261229"
curl -s "http://192.168.1.23:81/status?d=20261229" | findstr temp
curl -s "http://192.168.1.23:81/status?d=20261229" | findstr sd
curl -m 3 "http://192.168.1.23:81/status?d=20261229"
powershell -Command "(Invoke-RestMethod 'http://192.168.1.23:81/status?d=20261229') | Format-List"
powershell -Command "1..20 | % { (Invoke-RestMethod 'http://192.168.1.23:81/status?d=20261229').temp; Start-Sleep 5 }"
curl -o cap.jpg "http://192.168.1.23/capture.jpg"
curl -m 15 "http://192.168.1.23/diag"
curl "http://192.168.1.23:81/emo"
curl "http://192.168.1.23:81/reset?d=20261229"
curl -s "http://192.168.1.23/sd/list"
curl -s "http://192.168.1.23/sd/list?path=emo"
curl -s "http://192.168.1.23/sd/list?path=emo/archive"
curl -s "http://192.168.1.23/sd/file?path=emo/20261229.csv"
curl -o 0001.jpg "http://192.168.1.23/sd/file?path=emo/20261229/00/T000005_00001.jpg&dl=1"
curl -o fw_backup.bin "http://192.168.1.23/sd/file?path=backup/fw_standalone-1.3_app0.bin&dl=1"
curl -X POST --data-binary "@models\face.tflite" "http://192.168.1.23/sd/upload?path=models/face.tflite"
powershell -Command "Test-NetConnection 192.168.1.23 -Port 80"
powershell -Command "Test-NetConnection 192.168.1.23 -Port 81"
curl -I "http://192.168.1.23/"
start http://192.168.1.23/
```
