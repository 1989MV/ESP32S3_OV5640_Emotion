# ESP32-S3 + OV5640 表情识别（串口输出表情代号）

本仓库包含两个版本（按完成顺序）：

| 目录 | 说明 |
|---|---|
| [`OV5640_Emotion_Standalone/`](OV5640_Emotion_Standalone/) | **最终版**：ESP-IDF 工程，人脸检测 + 表情分类全部在板端运行（`esp-tflite-micro` + `esp-nn`，平均约 0.55~0.6 s/次，每 10 秒采样 1 次），不依赖浏览器；NVS 统计 + TF 卡自动存采样图/明细 CSV/归档/外置模型/固件备份 + 网页浏览下载 + OTA + 双 Wi-Fi 候选。 |
| 根目录 `OV5640_SimpleTest.ino` | 早期版：ESP32 只负责摄像头与网页，识别在浏览器用 MediaPipe Face Landmarker 完成（见下方说明）。 |

> Wi-Fi 账号密码不随仓库提供：`secrets.h` 已在 `.gitignore` 中；复制 `secrets.h.example` 为 `secrets.h` 填写自己的 2.4 GHz Wi-Fi 后重新编译即可。

---

## 早期版：浏览器 MediaPipe 识别（根目录 `OV5640_SimpleTest.ino`）

基于 ESP32-S3-WROOM-1-N16R8 + OV5640 摄像头的实时表情识别示例：
ESP32 负责摄像头采集、MJPEG 视频流和网页托管；浏览器打开板子网页后，用现成的预训练模型
**Google MediaPipe Face Landmarker** 在本地推理，把表情映射成代号回传给 ESP32，
ESP32 再从 USB 串口（115200）打印给电脑。**无需自己训练模型，也不占用 ESP32 算力。**

```
OV5640 ──► ESP32-S3 ──:80──► 浏览器（网页 + 实时视频）
              ▲                 └─ MediaPipe Face Landmarker 推理 → 表情代号
              └────:81 /emo─────┘
              │
              └─ USB 串口 115200 ──► 电脑： EMO:02,HAPPY,0.93
```

## 功能

- 保留 OV5640 实时视频（MJPEG）、抓拍、下载 JPG
- 网页端实时表情识别：**高兴 / 平静 / 难过 / 生气 / 惊讶 / 单眼眨眼 / 无人脸**（7 个代号）
- 识别结果通过控制通道回传，ESP32 串口按 `EMO:代号,名称,置信度` 输出，只在代号变化时打印一行
- 页面显示：实时画面 + 人脸框、结果卡片、6 类匹配度条、串口输出记录、状态指示灯
- 双 HTTP 服务：`:80` 页面/视频流，`:81` 只接收 `/emo` 与 `/status`，视频流长时间占用连接也不会堵住代号回传

## 硬件与开发环境

- 开发板：ESP32-S3-WROOM-1-N16R8（16MB Flash + 8MB OPI PSRAM）
- 摄像头：OV5640（DVP 8 位并行接口）
- 工具链：Arduino IDE + **arduino-esp32 4.0.0**（esp32 by Espressif Systems）
- 开发板设置（Arduino IDE「工具」菜单）：

| 选项 | 值 |
|---|---|
| Board | ESP32S3 Dev Module |
| PSRAM | OPI PSRAM |
| Flash Size | 16MB (128Mb) |
| Flash Mode | QIO 80MHz |
| Partition Scheme | Huge APP (3MB No OTA/1MB SPIFFS) |
| Upload Speed | 921600（或按实际） |

## 快速开始

1. 复制 `secrets.h.example` 为 `secrets.h`，填入你的 **2.4GHz** Wi-Fi 名称和密码：

   ```c
   #pragma once
   #define WIFI_SSID     "你的 Wi-Fi 名称"
   #define WIFI_PASSWORD "你的 Wi-Fi 密码"
   ```

   （`secrets.h` 已在 `.gitignore` 中，不会被提交；不创建它也可以，固件会用占位值并在连不上时开热点 `ESP32-OV5640` / `12345678`。）

2. 用 Arduino IDE 打开 `OV5640_SimpleTest.ino`，按上表设置开发板选项后编译并烧录。
3. ESP32 上电后，串口（115200）会打印 Wi-Fi 连接过程和访问地址，例如：

   ```
   http://192.168.10.23/
   ```

   IP 由路由器分配，以串口打印为准。
4. 用 **Chrome / Edge** 打开该地址。页面自动加载实时画面和识别模型，**首次打开需联网**下载约 5MB 的推理引擎与模型（国内走 jsDelivr 镜像，带多镜像回退），之后走浏览器缓存，一般 6～10 秒就绪。
5. 电脑串口助手打开同一串口（115200 8N1，换行 `\n`）即可看到代号输出。

> 说明：识别在浏览器中完成，**页面需保持打开**；关掉页面就没有识别、也没有串口代号。

## 串口协议

波特率 **115200**，8N1，`\n` 换行，**仅当代号变化时输出一行**：

```
EMO:02,HAPPY,0.93
```

| 代号 | 名称 | 含义 |
|---|---|---|
| `00` | `NONE` | 未检测到人脸 |
| `01` | `NEUTRAL` | 平静 |
| `02` | `HAPPY` | 高兴 / 微笑 |
| `03` | `SAD` | 难过 |
| `04` | `ANGRY` | 生气 |
| `05` | `SURPRISED` | 惊讶 |
| `06` | `WINK` | 单眼眨眼 |

电脑端解析示例（Python）：

```python
import re
m = re.search(r"EMO:(\d+),(\w+),([\d.]+)", line)
if m:
    code, name, score = int(m.group(1)), m.group(2), float(m.group(3))
```

## 网页端说明

- 实时画面 + 人脸框（颜色跟随当前表情）
- 结果卡片：表情图标、英文/中文名、代号、置信度
- 表情匹配度：6 类实时分值条（指数滑动平均平滑后的匹配度）
- 串口输出记录：最近 8 条回传记录，右上角徽标显示最近一行实际串口内容
- 按钮：暂停/继续识别（画面继续预览）、抓拍当前画面（新标签页打开）、下载 JPG（浏览器本地另存，不打断视频流）
- 稳定判定：结果持续约 0.42 秒才切换并回传，避免抖动刷屏；无人脸持续约 0.9 秒才回传 `00,NONE`
- 回传确认：页面每 2 秒核对一次回传是否成功，失败自动重发

## HTTP 接口

| 端口 | 路径 | 说明 |
|---|---|---|
| 80 | `/` | 控制页面（HTML/JS 内嵌在固件中） |
| 80 | `/stream` | MJPEG 实时视频流 |
| 80 | `/capture` | 抓拍单帧 JPG |
| 80 | `/download` | 下载 JPG |
| 81 | `/emo?code=2&s=0.93` | 回传表情代号（写入串口并打印） |
| 81 | `/status` | 查询当前表情代号与计数 |

## 修改入口

- **表情判定公式与阈值**：`OV5640_SimpleTest.ino` 中 `INDEX_HTML` 里的 `rawScores()` / `decide()`（JavaScript）。
- **代号 / 名称表**：JS 的 `LABELS` 与固件里的 `EMO_NAMES[]`，两处保持一致即可。
- **模型 / CDN 地址**：JS 顶部的 `LIB_BASES`、`MODEL_URLS`（多镜像自动回退，含 Google 官方源兜底）。
- **换 Wi-Fi**：修改 `secrets.h` 中的 `WIFI_SSID` / `WIFI_PASSWORD`。

## 排查

- **页面打不开**：看串口打印的是 STA 模式 IP 还是热点 `192.168.4.1`。热点模式下电脑连 ESP32 热点会断外网，模型 CDN 拉不下来，应让 ESP32 连到有外网的路由器。
- **模型加载失败**：电脑需能访问 `fastly.jsdelivr.net` 或其余备用镜像；页面会给出重试按钮。
- **串口混入 ROM 启动日志**：正常现象，识别输出行为固定前缀 `EMO:`。
- **摄像头无画面**：确认 OV5640 排线、供电，以及 PSRAM 选项为 OPI PSRAM。

## 文件

| 文件 | 说明 |
|---|---|
| `OV5640_SimpleTest.ino` | 固件 + 内嵌网页（单文件工程） |
| `secrets.h.example` | Wi-Fi 配置模板（复制为 `secrets.h` 使用） |
| `.gitignore` | 排除 `secrets.h` 与构建产物 |

## 许可

MIT
