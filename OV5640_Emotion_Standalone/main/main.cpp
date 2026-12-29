/*
 * OV5640_Emotion_Standalone —— ESP32-S3 板端独立表情采样统计版（ESP-IDF + esp-tflite-micro / esp-nn）
 *
 * 与旧版（浏览器 MediaPipe 识别 + 板子只统计）的区别：
 *   1. 人脸检测（BlazeFace int8 128x128）与表情分类（pupil int8 48x48 灰度）全部在板子上运行，
 *      由 esp-tflite-micro + esp-nn（ESP32-S3 SIMD 汇编加速）推理，不依赖电脑/浏览器/外网。
 *   2. 板子每 10 秒自动采样 1 次：取 QVGA RGB565 帧 → 人脸检测 → 取最大人脸 → 表情分类
 *      → 串口打印 EMO:xx,NAME,0.xx → 累计到 NVS 当日统计 → 保存最新采样画面（JPEG）。
 *   3. 网页只做展示：今日各表情次数/占比、最近结果、芯片温度、最新采样画面（可切实时 MJPEG）、
 *      固件 OTA 更新、清空统计。页面无需联网下载任何模型。
 *   4. 统计存 NVS（命名空间 emostat2），断电不丢；日期变化（NTP 或网页带日期）自动清零；
 *      未检测到人脸（NONE）不计入统计。
 *   5. 串口 115200，格式与旧版一致：EMO:02,HAPPY,0.93
 *
 * 代号表（8 类，无 WINK）：
 *   00=NONE 无人脸 | 01=NEUTRAL 平静 | 02=HAPPY 高兴 | 03=SAD 难过
 *   04=ANGRY 生气  | 05=SURPRISED 惊讶 | 06=FEAR 害怕 | 07=DISGUST 厌恶
 *
 * 分区布局与 Arduino "16M Flash (3MB APP/9.9MB FATFS)" 完全一致（见 partitions.csv），
 * 因此本固件与旧统计版可以通过 OTA 互相刷写。
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"

#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "lwip/netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_image_format.h"
#include "esp_http_server.h"
#include "esp_sntp.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/temperature_sensor.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "esp_vfs_fat.h"

#include "esp_camera.h"
#include "img_converters.h"

#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"
#include "flatbuffers/verifier.h"

#include "emotion_models.h"
// Wi-Fi 账号密码放在本地的 secrets.h（已被 .gitignore 忽略，不提交）；缺失时用下面的占位值
#if __has_include("secrets.h")
#include "secrets.h"
#endif

// ============================================================================
// 1. Wi-Fi 配置
// ============================================================================
#ifndef WIFI_SSID
#define WIFI_SSID     "your-wifi-ssid"
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD "your-wifi-password"
#endif
// 备用 Wi-Fi（secrets.h 未配置时留空，自动跳过）
#ifndef WIFI_SSID2
#define WIFI_SSID2     ""
#endif
#ifndef WIFI_PASSWORD2
#define WIFI_PASSWORD2 ""
#endif
struct WifiCred {
  const char *ssid;
  const char *pass;
};
// Wi-Fi 候选列表：按顺序尝试，全部失败才切热点模式
static const WifiCred kWifiList[] = {
  { WIFI_SSID2, WIFI_PASSWORD2 },   // 第一优先：可访问公网的热点（NTP 校时正常）
  { WIFI_SSID,  WIFI_PASSWORD },    // 第二：备用网络
};

static const char *AP_SSID = "ESP32-OV5640";
static const char *AP_PASS = "12345678";

// ============================================================================
// 2. 引脚定义（已验证成功的 ESP32-S3-WROOM-1-N16R8 CAM 引脚）
// ============================================================================
#define PIN_PWDN  -1
#define PIN_RESET -1
#define PIN_XCLK  15
#define PIN_SIOD   4
#define PIN_SIOC   5
#define PIN_VSYNC  6
#define PIN_HREF   7
#define PIN_PCLK  13
#define PIN_D0    11
#define PIN_D1     9
#define PIN_D2     8
#define PIN_D3    10
#define PIN_D4    12
#define PIN_D5    18
#define PIN_D6    17
#define PIN_D7    16

// ============================================================================
// 3. 常量
// ============================================================================
static const char *FW_VER = "standalone-1.3";

static const int CAM_W = 320;
static const int CAM_H = 240;

#define SAMPLE_PERIOD_US   (10LL * 1000 * 1000)   // 每 10 秒采样 1 次
#define FACE_THRESHOLD     0.50f                  // 人脸分数阈值
#define FACE_NMS_IOU       0.30f
#define FACE_MIN_PIXELS    24                     // 人脸框最小边长（像素）
#define SNAP_MAX_BYTES     (128 * 1024)           // 最新采样画面 JPEG 上限

// ============================================================================
// 4. 表情代号
// ============================================================================
enum EmoCode {
  EMO_NONE = 0, EMO_NEUTRAL = 1, EMO_HAPPY = 2, EMO_SAD = 3,
  EMO_ANGRY = 4, EMO_SURPRISED = 5, EMO_FEAR = 6, EMO_DISGUST = 7, EMO_MAX = 7
};
static const char *EMO_NAMES[] = {
  "NONE", "NEUTRAL", "HAPPY", "SAD", "ANGRY", "SURPRISED", "FEAR", "DISGUST"
};
// pupil.tflite 输出顺序：[surprise, fear, disgust, happy, sad, anger, neutral]
static const int PUPIL_TO_CODE[7] = {
  EMO_SURPRISED, EMO_FEAR, EMO_DISGUST, EMO_HAPPY, EMO_SAD, EMO_ANGRY, EMO_NEUTRAL
};
static const char *emo_name(int code) {
  return (code >= 0 && code <= EMO_MAX) ? EMO_NAMES[code] : "UNKNOWN";
}

// ============================================================================
// 5. 统计（NVS 命名空间 emostat2，断电不丢，每日清零；NONE 不计入）
// ============================================================================
static nvs_handle_t g_nvs = 0;
static bool g_nvsOk = false;
static uint32_t g_day = 0;                  // YYYYMMDD
static uint32_t g_total = 0;                // 当日有效采样数（不含 NONE）
static uint32_t g_counts[EMO_MAX + 1] = {0};
static uint32_t g_noneSamples = 0;          // 本次开机以来未检出人脸的次数（仅展示）
static uint32_t g_pageDay = 0;              // 最近一次网页/接口带来的日期（NTP 未同步时的兜底）

static void stats_load() {
  if (nvs_open("emostat2", NVS_READWRITE, &g_nvs) != ESP_OK) {
    g_nvsOk = false;
    printf("[STATS] 打开 NVS 命名空间 emostat2 失败，统计仅保存在内存\n");
    return;
  }
  g_nvsOk = true;
  uint32_t v = 0;
  if (nvs_get_u32(g_nvs, "day", &v) == ESP_OK) g_day = v;
  for (int i = 0; i <= EMO_MAX; i++) {
    char key[6];
    snprintf(key, sizeof(key), "c%d", i);
    v = 0;
    if (nvs_get_u32(g_nvs, key, &v) == ESP_OK) g_counts[i] = v;
  }
  g_counts[EMO_NONE] = 0;
  uint32_t sum = 0;
  for (int i = EMO_NEUTRAL; i <= EMO_MAX; i++) sum += g_counts[i];
  v = 0;
  if (nvs_get_u32(g_nvs, "total", &v) != ESP_OK || v != sum) {
    g_total = sum;   // 数据自愈：以分项之和为准
  } else {
    g_total = v;
  }
}

static void stats_save() {
  if (!g_nvsOk) return;
  nvs_set_u32(g_nvs, "day", g_day);
  nvs_set_u32(g_nvs, "total", g_total);
  for (int i = 0; i <= EMO_MAX; i++) {
    char key[6];
    snprintf(key, sizeof(key), "c%d", i);
    nvs_set_u32(g_nvs, key, g_counts[i]);
  }
  nvs_commit(g_nvs);
}

static uint32_t day_parse(const char *s) {
  if (!s || !*s) return 0;
  uint32_t digits = 0, val = 0;
  for (const char *p = s; *p; p++) {
    if (*p == '-') continue;
    if (*p < '0' || *p > '9') return 0;
    val = val * 10 + (uint32_t)(*p - '0');
    if (++digits > 8) return 0;
  }
  if (digits != 8) return 0;
  uint32_t m = (val / 100) % 100, d = val % 100;
  if (val / 10000 < 2020 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
  return val;
}

static uint32_t day_from_rtc() {
  time_t now = time(nullptr);
  if (now < 1700000000) return 0;   // 未校时
  struct tm tmv;
  localtime_r(&now, &tmv);
  return (uint32_t)(tmv.tm_year + 1900) * 10000 + (uint32_t)(tmv.tm_mon + 1) * 100 + (uint32_t)tmv.tm_mday;
}

static uint32_t current_day() {
  uint32_t d = day_from_rtc();
  return d ? d : g_pageDay;
}

static void sd_archive_day(uint32_t oldDay);   // 定义在 6.5 节：跨天清零前把旧日统计归档到 TF 卡
static void sd_prune_old_images(void);         // 定义在 6.5 节：清理超过保留天数的采样图目录

// 日期变化即清零；返回 true 表示清空过。g_day==0 时只认领日期（首次运行/未校时先采样的情形）
static bool stats_ensure_day(uint32_t day) {
  if (day == 0 || day == g_day) return false;
  if (g_day == 0) {
    g_day = day;
    stats_save();
    printf("[STATS] 首次确定日期 %08lu\n", (unsigned long)g_day);
    return false;
  }
  sd_archive_day(g_day);   // 清零前先把旧的一天归档到 SD 卡（未插卡自动跳过）
  for (int i = 0; i <= EMO_MAX; i++) g_counts[i] = 0;
  g_total = 0;
  g_day = day;
  stats_save();
  printf("[STATS] 日期 %08lu，当日统计已清零\n", (unsigned long)g_day);
  return true;
}

static void stats_clear(uint32_t day) {
  for (int i = 0; i <= EMO_MAX; i++) g_counts[i] = 0;
  g_total = 0;
  if (day != 0) g_day = day;
  stats_save();
  printf("[STATS] 手动清空当日统计\n");
}

static int stats_json(char *buf, size_t n) {
  char cnt[128] = {0}, pct[160] = {0};
  size_t pos = 0;
  for (int i = 0; i <= EMO_MAX; i++) {
    pos += (size_t)snprintf(cnt + pos, sizeof(cnt) - pos, "%s%lu", i ? "," : "", (unsigned long)g_counts[i]);
  }
  pos = 0;
  for (int i = 0; i <= EMO_MAX; i++) {
    double p = g_total ? (100.0 * (double)g_counts[i] / (double)g_total) : 0.0;
    pos += (size_t)snprintf(pct + pos, sizeof(pct) - pos, "%s%.1f", i ? "," : "", p);
  }
  return snprintf(buf, n, "\"day\":\"%08lu\",\"total\":%lu,\"cnt\":[%s],\"pct\":[%s]",
                  (unsigned long)g_day, (unsigned long)g_total, cnt, pct);
}

// ============================================================================
// 6. 芯片温度
// ============================================================================
static temperature_sensor_handle_t g_tsens = NULL;

static bool tsens_begin() {
  if (g_tsens) return true;
  temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
  if (temperature_sensor_install(&cfg, &g_tsens) != ESP_OK) { g_tsens = NULL; return false; }
  if (temperature_sensor_enable(g_tsens) != ESP_OK) {
    temperature_sensor_uninstall(g_tsens);
    g_tsens = NULL;
    return false;
  }
  return true;
}

static float chip_temp_c() {
  float c = NAN;
  if (!tsens_begin()) return NAN;
  if (temperature_sensor_get_celsius(g_tsens, &c) != ESP_OK) return NAN;
  return c;
}

// ============================================================================
// 6.5 TF 卡（SDMMC 1-bit：CLK=GPIO39 CMD=GPIO38 D0=GPIO40）储存使用情况
//     只挂载并读取 FAT 容量/剩余（上电挂载一次，/status 查询时按需刷新，3 秒节流）
// ============================================================================
#define SD_PIN_CLK  39
#define SD_PIN_CMD  38
#define SD_PIN_D0   40

static bool     g_sdMounted = false;
static bool     g_sdOk = false;            // 最近一次容量查询是否成功
static uint64_t g_sdTotal = 0, g_sdUsed = 0, g_sdFree = 0;   // 字节
static uint32_t g_sdCardMB = 0;            // 卡物理容量（MB，来自 CSD）
static int64_t  g_sdLastQueryUs = 0;

static void sd_refresh(bool force) {
  if (!g_sdMounted) return;
  int64_t now = esp_timer_get_time();
  if (!force && g_sdOk && g_sdLastQueryUs && (now - g_sdLastQueryUs) < 3000000LL) return;
  g_sdLastQueryUs = now;
  uint64_t tot = 0, fre = 0;
  esp_err_t err = esp_vfs_fat_info("/sdcard", &tot, &fre);
  if (err != ESP_OK || tot == 0) {
    g_sdOk = false;
    printf("[SD] 读取容量失败: %s（卡是否被拔出？）\n", esp_err_to_name(err));
    return;
  }
  g_sdTotal = tot;
  g_sdFree = fre;
  g_sdUsed = (tot > fre) ? (tot - fre) : 0;
  g_sdOk = true;
}

static void sd_begin() {
  if (g_sdMounted) return;
  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.flags = SDMMC_HOST_FLAG_1BIT;          // 1-bit 模式
  host.slot = SDMMC_HOST_SLOT_1;
  host.max_freq_khz = SDMMC_FREQ_DEFAULT;     // 20 MHz（够读容量，稳定）

  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.clk = (gpio_num_t)SD_PIN_CLK;
  slot.cmd = (gpio_num_t)SD_PIN_CMD;
  slot.d0  = (gpio_num_t)SD_PIN_D0;
  slot.width = 1;
  slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

  esp_vfs_fat_sdmmc_mount_config_t mcfg = {
    .format_if_mount_failed = false,
    .max_files = 2,
    .allocation_unit_size = 16 * 1024,
    .disk_status_check_enable = false,
    .use_one_fat = false,
  };

  int64_t t0 = esp_timer_get_time();
  sdmmc_card_t *card = NULL;
  esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mcfg, &card);
  if (err != ESP_OK || card == NULL) {
    printf("[SD] TF 卡未挂载（%s）：未插卡 / 不是 FAT32 / 卡座接触不良；状态里显示「未插卡」\n",
           esp_err_to_name(err));
    return;
  }
  g_sdMounted = true;
  g_sdCardMB = (uint32_t)(((uint64_t)card->csd.capacity * card->csd.sector_size) / (1024ULL * 1024ULL));
  sd_refresh(true);
  printf("[SD] TF 卡已挂载（%ld ms）：容量 %lu MB，FAT 总 %llu MB，已用 %llu MB，剩余 %llu MB\n",
         (long)((esp_timer_get_time() - t0) / 1000), (unsigned long)g_sdCardMB,
         (unsigned long long)(g_sdTotal / 1048576ULL), (unsigned long long)(g_sdUsed / 1048576ULL),
         (unsigned long long)(g_sdFree / 1048576ULL));
}

// ---------- TF 卡扩展功能：目录结构 ----------
//   /sdcard/emo/YYYYMMDD.csv                    每日采样明细（追加，UTF-8 BOM + 表头）
//   /sdcard/emo/YYYYMMDD/HH/HHMMSS_sssss.jpg    每次采样图（按天/小时分目录，默认保留最近 30 天）
//   /sdcard/emo/archive/YYYYMMDD_summary.csv    跨天归档的当日汇总
//   /sdcard/backup/fw_<版本>_<app槽>.bin        当前运行固件备份
//   /sdcard/models/face.tflite / emotion.tflite 外置模型（存在且校验通过则开机优先加载）
#define SD_ROOT             "/sdcard"
#define SD_EMO_DIR          "/sdcard/emo"
#define SD_ARCHIVE_DIR      "/sdcard/emo/archive"
#define SD_BACKUP_DIR       "/sdcard/backup"
#define SD_MODEL_DIR        "/sdcard/models"
#define SD_KEEP_IMAGE_DAYS  30     // 采样图只保留最近 N 天，更早的日期目录在启动/跨天时清理

static void sd_mkdir(const char *path) {
  if (!g_sdMounted) return;
  struct stat st;
  if (stat(path, &st) == 0) return;
  if (mkdir(path, 0775) != 0 && errno != EEXIST) {
    printf("[SD] 创建目录失败 %s (errno=%d)\n", path, errno);
  }
}

// 递归创建目录（路径形如 /sdcard/emo/20261229/20）
static void sd_mkdir_all(const char *path) {
  if (!g_sdMounted) return;
  char tmp[160];
  snprintf(tmp, sizeof(tmp), "%s", path);
  const size_t len = strlen(tmp);
  const size_t rootLen = strlen(SD_ROOT);
  const size_t start = (len >= rootLen && strncmp(tmp, SD_ROOT, rootLen) == 0) ? rootLen : 0;
  for (char *p = tmp + start; *p; p++) {
    if (*p == '/') {
      *p = 0;
      if (tmp[0]) sd_mkdir(tmp);
      *p = '/';
    }
  }
  if (tmp[0]) sd_mkdir(tmp);
}

static bool sd_is_digits8(const char *s) {
  if (strlen(s) != 8) return false;
  for (int i = 0; i < 8; i++) if (s[i] < '0' || s[i] > '9') return false;
  return true;
}

// 删除一个日期目录（结构固定为 日期/小时/文件，最多 2 层）
static void sd_rm_date_dir(const char *dateDir) {
  DIR *d = opendir(dateDir);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    char p[320];
    snprintf(p, sizeof(p), "%s/%s", dateDir, de->d_name);
    struct stat st;
    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
      DIR *h = opendir(p);
      if (h) {
        struct dirent *he;
        while ((he = readdir(h)) != NULL) {
          if (!strcmp(he->d_name, ".") || !strcmp(he->d_name, "..")) continue;
          char f2[600];
          snprintf(f2, sizeof(f2), "%s/%s", p, he->d_name);
          unlink(f2);
        }
        closedir(h);
      }
      rmdir(p);
    } else {
      unlink(p);
    }
  }
  closedir(d);
  rmdir(dateDir);
}

// 采样图按日期目录保留最近 SD_KEEP_IMAGE_DAYS 天，更早的日期目录整体删除（CSV 明细/归档文件不动）
static void sd_prune_old_images(void) {
  if (!g_sdMounted) return;
  DIR *d = opendir(SD_EMO_DIR);
  if (!d) return;
  char names[64][9];
  int n = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL && n < 64) {
    if (!sd_is_digits8(de->d_name)) continue;
    char p[64];
    snprintf(p, sizeof(p), SD_EMO_DIR "/%s", de->d_name);
    struct stat st;
    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
      memcpy(names[n], de->d_name, 9);
      n++;
    }
  }
  closedir(d);
  if (n <= SD_KEEP_IMAGE_DAYS) return;
  // 升序插入排序（YYYYMMDD 字典序即日期序）
  for (int i = 1; i < n; i++) {
    char key[9];
    memcpy(key, names[i], 9);
    int j = i - 1;
    while (j >= 0 && strcmp(names[j], key) > 0) { memcpy(names[j + 1], names[j], 9); j--; }
    memcpy(names[j + 1], key, 9);
  }
  int delN = n - SD_KEEP_IMAGE_DAYS;
  for (int i = 0; i < delN; i++) {
    char p[64];
    snprintf(p, sizeof(p), SD_EMO_DIR "/%.8s", names[i]);
    sd_rm_date_dir(p);
    printf("[SD] 清理旧采样图目录 emo/%s（保留最近 %d 天）\n", names[i], SD_KEEP_IMAGE_DAYS);
  }
}

// 跨天归档：把旧的一天统计写入 emo/archive/YYYYMMDD_summary.csv（在 NVS 清零前调用）
static void sd_archive_day(uint32_t oldDay) {
  if (!g_sdMounted || oldDay == 0) return;
  sd_mkdir_all(SD_ARCHIVE_DIR);
  char path[96];
  snprintf(path, sizeof(path), SD_ARCHIVE_DIR "/%08lu_summary.csv", (unsigned long)oldDay);
  char nowStr[24] = "-";
  time_t now = time(nullptr);
  if (now >= 1700000000) {
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(nowStr, sizeof(nowStr), "%Y-%m-%d %H:%M:%S", &tmv);
  }
  char line[256];
  snprintf(line, sizeof(line), "%08lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%s\r\n",
           (unsigned long)oldDay, (unsigned long)g_total,
           (unsigned long)g_counts[EMO_NEUTRAL], (unsigned long)g_counts[EMO_HAPPY],
           (unsigned long)g_counts[EMO_SAD], (unsigned long)g_counts[EMO_ANGRY],
           (unsigned long)g_counts[EMO_SURPRISED], (unsigned long)g_counts[EMO_FEAR],
           (unsigned long)g_counts[EMO_DISGUST], nowStr);
  static const char *HDR =
      "\xEF\xBB\xBF" "date,total,NEUTRAL,HAPPY,SAD,ANGRY,SURPRISED,FEAR,DISGUST,archive_time\r\n";
  FILE *f = fopen(path, "a");
  if (!f) {
    printf("[SD] 归档写入失败: %s\n", path);
    return;
  }
  fseek(f, 0, SEEK_END);
  if (ftell(f) == 0) fputs(HDR, f);
  fputs(line, f);
  fclose(f);
  printf("[SD] 已归档 %08lu 日统计（total=%lu）→ emo/archive/%08lu_summary.csv\n",
         (unsigned long)oldDay, (unsigned long)g_total, (unsigned long)oldDay);
  sd_prune_old_images();
  sd_refresh(true);
}

// 把当前运行的固件备份到 /sdcard/backup/fw_<版本>_<app槽>.bin（同大小已存在则跳过）
static void sd_backup_firmware_once(void) {
  if (!g_sdMounted) return;
  const esp_partition_t *run = esp_ota_get_running_partition();
  if (!run) return;
  esp_partition_pos_t pos = { .offset = run->address, .size = run->size };
  esp_image_metadata_t meta;
  memset(&meta, 0, sizeof(meta));
  esp_err_t err = esp_image_verify(ESP_IMAGE_VERIFY, &pos, &meta);
  if (err != ESP_OK || meta.image_len == 0) {
    printf("[SD] 固件备份失败：解析运行镜像出错 (%s)\n", esp_err_to_name(err));
    return;
  }
  sd_mkdir_all(SD_BACKUP_DIR);
  char path[128];
  snprintf(path, sizeof(path), SD_BACKUP_DIR "/fw_%s_%s.bin", FW_VER, run->label);
  size_t len = (size_t)meta.image_len;
  struct stat st;
  if (stat(path, &st) == 0 && (size_t)st.st_size == len) {
    printf("[SD] 固件备份已存在：backup/fw_%s_%s.bin（%u 字节），跳过\n", FW_VER, run->label, (unsigned)len);
    return;
  }
  static uint8_t bbuf[4096];
  int64_t t0 = esp_timer_get_time();
  FILE *f = fopen(path, "wb");
  if (!f) {
    printf("[SD] 固件备份失败：无法创建 %s (errno=%d)\n", path, errno);
    return;
  }
  bool ok = true;
  for (size_t off = 0; off < len; off += sizeof(bbuf)) {
    size_t n = len - off;
    if (n > sizeof(bbuf)) n = sizeof(bbuf);
    if (esp_partition_read(run, off, bbuf, n) != ESP_OK || fwrite(bbuf, 1, n, f) != n) { ok = false; break; }
  }
  fclose(f);
  if (!ok) {
    remove(path);
    printf("[SD] 固件备份写入失败\n");
    return;
  }
  printf("[SD] 已备份当前固件（%s）→ backup/fw_%s_%s.bin（%u 字节，%ld ms）\n",
         FW_VER, FW_VER, run->label, (unsigned)len, (long)((esp_timer_get_time() - t0) / 1000));
  sd_refresh(true);
}

// 后台一次性任务：建目录、清理旧采样图、备份当前固件（不阻塞启动与采样）
static void sd_bg_task(void *arg) {
  (void)arg;
  vTaskDelay(pdMS_TO_TICKS(600));
  if (g_sdMounted) {
    sd_mkdir_all("/sdcard");
    sd_mkdir_all(SD_EMO_DIR);
    sd_mkdir_all(SD_ARCHIVE_DIR);
    sd_mkdir_all(SD_BACKUP_DIR);
    sd_mkdir_all(SD_MODEL_DIR);
    sd_prune_old_images();
    sd_backup_firmware_once();
  }
  vTaskDelete(NULL);
}

// ============================================================================
// 7. 摄像头（QVGA RGB565，帧缓冲在 PSRAM）
// ============================================================================
static camera_config_t g_camcfg;
static SemaphoreHandle_t g_camMux = NULL;
static uint8_t *g_frameBuf = NULL;         // 采样时把一帧拷贝到这里，尽快释放摄像头缓冲

static esp_err_t camera_begin() {
  memset(&g_camcfg, 0, sizeof(g_camcfg));
  g_camcfg.ledc_channel = LEDC_CHANNEL_0;
  g_camcfg.ledc_timer = LEDC_TIMER_0;
  g_camcfg.pin_d0 = PIN_D0; g_camcfg.pin_d1 = PIN_D1; g_camcfg.pin_d2 = PIN_D2; g_camcfg.pin_d3 = PIN_D3;
  g_camcfg.pin_d4 = PIN_D4; g_camcfg.pin_d5 = PIN_D5; g_camcfg.pin_d6 = PIN_D6; g_camcfg.pin_d7 = PIN_D7;
  g_camcfg.pin_xclk = PIN_XCLK; g_camcfg.pin_pclk = PIN_PCLK;
  g_camcfg.pin_vsync = PIN_VSYNC; g_camcfg.pin_href = PIN_HREF;
  g_camcfg.pin_sccb_sda = PIN_SIOD;
  g_camcfg.pin_sccb_scl = PIN_SIOC;
  g_camcfg.pin_pwdn = PIN_PWDN; g_camcfg.pin_reset = PIN_RESET;
  g_camcfg.xclk_freq_hz = 20000000;
  g_camcfg.pixel_format = PIXFORMAT_RGB565;
  g_camcfg.frame_size = FRAMESIZE_QVGA;   // 320x240
  g_camcfg.jpeg_quality = 12;
  g_camcfg.fb_count = 2;
  g_camcfg.fb_location = CAMERA_FB_IN_PSRAM;
  g_camcfg.grab_mode = CAMERA_GRAB_LATEST;

  esp_err_t err = esp_camera_init(&g_camcfg);
  printf("esp_camera_init(QVGA RGB565) = 0x%x\n", err);
  if (err != ESP_OK) return err;
  sensor_t *s = esp_camera_sensor_get();
  if (s) printf("camera PID = 0x%04X (OV5640 应为 0x5640)\n", s->id.PID);
  return ESP_OK;
}

// ============================================================================
// 8. 预处理（与 PC 端验证过的 Python 参考实现一致）
// ============================================================================
static inline void rgb565_to_rgb(uint16_t p, float *r, float *g, float *b) {
  int r5 = (p >> 11) & 0x1F, g6 = (p >> 5) & 0x3F, b5 = p & 0x1F;
  *r = (float)((r5 << 3) | (r5 >> 2));
  *g = (float)((g6 << 2) | (g6 >> 4));
  *b = (float)((b5 << 3) | (b5 >> 2));
}

static inline uint16_t rd565(const uint8_t *buf, int x, int y) {
  int i = (y * CAM_W + x) * 2;
  return (uint16_t)(buf[i] | (buf[i + 1] << 8));
}

// 320x240 RGB565 双线性缩放到 128x128，归一化到 [-1,1] 写入 float 输入张量
static void preprocess_face(const uint8_t *buf, float *dst) {
  const float sx = (float)CAM_W / 128.0f, sy = (float)CAM_H / 128.0f;
  for (int y = 0; y < 128; y++) {
    float fy = (y + 0.5f) * sy - 0.5f;
    int y0 = (int)floorf(fy); float wy = fy - y0;
    int y1 = y0 + 1;
    if (y0 < 0) y0 = 0;
    if (y1 < 0) y1 = 0;
    if (y0 > CAM_H - 1) y0 = CAM_H - 1;
    if (y1 > CAM_H - 1) y1 = CAM_H - 1;
    for (int x = 0; x < 128; x++) {
      float fx = (x + 0.5f) * sx - 0.5f;
      int x0 = (int)floorf(fx); float wx = fx - x0;
      int x1 = x0 + 1;
      if (x0 < 0) x0 = 0;
    if (x1 < 0) x1 = 0;
      if (x0 > CAM_W - 1) x0 = CAM_W - 1;
    if (x1 > CAM_W - 1) x1 = CAM_W - 1;
      float r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
      rgb565_to_rgb(rd565(buf, x0, y0), &r00, &g00, &b00);
      rgb565_to_rgb(rd565(buf, x1, y0), &r01, &g01, &b01);
      rgb565_to_rgb(rd565(buf, x0, y1), &r10, &g10, &b10);
      rgb565_to_rgb(rd565(buf, x1, y1), &r11, &g11, &b11);
      float r = (r00 * (1 - wx) + r01 * wx) * (1 - wy) + (r10 * (1 - wx) + r11 * wx) * wy;
      float g = (g00 * (1 - wx) + g01 * wx) * (1 - wy) + (g10 * (1 - wx) + g11 * wx) * wy;
      float b = (b00 * (1 - wx) + b01 * wx) * (1 - wy) + (b10 * (1 - wx) + b11 * wx) * wy;
      float *o = dst + (y * 128 + x) * 3;
      o[0] = (r - 127.5f) / 127.5f;
      o[1] = (g - 127.5f) / 127.5f;
      o[2] = (b - 127.5f) / 127.5f;
    }
  }
}

// 按人脸框（归一化）外扩 10% 裁成 48x48 灰度
static void preprocess_emotion(const uint8_t *buf, float bx1, float by1, float bx2, float by2, uint8_t *dst) {
  float w = bx2 - bx1, h = by2 - by1;
  float cx = (bx1 + bx2) * 0.5f, cy = (by1 + by2) * 0.5f;
  w *= 1.1f; h *= 1.1f;
  float fx1 = (cx - w * 0.5f) * CAM_W, fx2 = (cx + w * 0.5f) * CAM_W;
  float fy1 = (cy - h * 0.5f) * CAM_H, fy2 = (cy + h * 0.5f) * CAM_H;
  if (fx1 < 0) fx1 = 0;
    if (fy1 < 0) fy1 = 0;
  if (fx2 > CAM_W - 1) fx2 = CAM_W - 1;
    if (fy2 > CAM_H - 1) fy2 = CAM_H - 1;
  float cw = fx2 - fx1, ch = fy2 - fy1;
  if (cw < 8) cw = 8;
    if (ch < 8) ch = 8;
  for (int oy = 0; oy < 48; oy++) {
    float sy = fy1 + (oy + 0.5f) * ch / 48.0f - 0.5f;
    int y0 = (int)floorf(sy); float wy = sy - y0; int y1 = y0 + 1;
    if (y0 < 0) y0 = 0;
    if (y1 < 0) y1 = 0;
    if (y0 > CAM_H - 1) y0 = CAM_H - 1;
    if (y1 > CAM_H - 1) y1 = CAM_H - 1;
    for (int ox = 0; ox < 48; ox++) {
      float sx = fx1 + (ox + 0.5f) * cw / 48.0f - 0.5f;
      int x0 = (int)floorf(sx); float wx = sx - x0; int x1 = x0 + 1;
      if (x0 < 0) x0 = 0;
    if (x1 < 0) x1 = 0;
      if (x0 > CAM_W - 1) x0 = CAM_W - 1;
    if (x1 > CAM_W - 1) x1 = CAM_W - 1;
      float r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
      rgb565_to_rgb(rd565(buf, x0, y0), &r00, &g00, &b00);
      rgb565_to_rgb(rd565(buf, x1, y0), &r01, &g01, &b01);
      rgb565_to_rgb(rd565(buf, x0, y1), &r10, &g10, &b10);
      rgb565_to_rgb(rd565(buf, x1, y1), &r11, &g11, &b11);
      float r = (r00 * (1 - wx) + r01 * wx) * (1 - wy) + (r10 * (1 - wx) + r11 * wx) * wy;
      float g = (g00 * (1 - wx) + g01 * wx) * (1 - wy) + (g10 * (1 - wx) + g11 * wx) * wy;
      float b = (b00 * (1 - wx) + b01 * wx) * (1 - wy) + (b10 * (1 - wx) + b11 * wx) * wy;
      int gray = (int)(0.299f * r + 0.587f * g + 0.114f * b + 0.5f);
      if (gray < 0) gray = 0;
    if (gray > 255) gray = 255;
      dst[oy * 48 + ox] = (uint8_t)gray;
    }
  }
}

// ============================================================================
// 9. TFLite Micro：模型、解释器、锚框
// ============================================================================
#define ANCHORS         896
#define FACE_ARENA_SIZE (1536 * 1024)
#define EMO_ARENA_SIZE  (384 * 1024)

static float g_ax[ANCHORS], g_ay[ANCHORS];

static uint8_t *g_faceArena = NULL;
static uint8_t *g_emoArena = NULL;
static tflite::MicroMutableOpResolver<16> g_resolver;
static tflite::MicroInterpreter *g_faceInterp = NULL;
static tflite::MicroInterpreter *g_emoInterp = NULL;
static TfLiteTensor *g_faceIn = NULL, *g_faceCls = NULL, *g_faceReg = NULL;
static TfLiteTensor *g_emoIn = NULL, *g_emoOut = NULL;

static void make_anchors() {
  const int strides[4] = {8, 16, 16, 16};
  int idx = 0, layer = 0;
  while (layer < 4) {
    int last = layer, types = 0;
    while (last < 4 && strides[last] == strides[layer]) { types += 2; last++; }
    int fm = (128 + strides[layer] - 1) / strides[layer];
    for (int y = 0; y < fm; y++)
      for (int x = 0; x < fm; x++)
        for (int t = 0; t < types; t++) {
          if (idx < ANCHORS) { g_ax[idx] = (x + 0.5f) / fm; g_ay[idx] = (y + 0.5f) / fm; idx++; }
        }
    layer = last;
  }
}

static uint8_t *alloc_arena(size_t bytes) {
  uint8_t *raw = (uint8_t *)heap_caps_malloc(bytes + 32, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!raw) return NULL;
  uintptr_t p = ((uintptr_t)raw + 15) & ~(uintptr_t)15;
  return (uint8_t *)p;
}

static uint8_t *g_faceModelBuf = NULL;   // 外置模型（PSRAM；NULL 表示使用内置模型）
static uint8_t *g_emoModelBuf = NULL;
static uint32_t g_faceInBytes = 0, g_emoInBytes = 0;   // 内置模型输入字节数，用于校验外置模型是否匹配

static bool tflm_build_face(const uint8_t *data, uint32_t len, bool fromSd) {
  if (!g_faceArena && !(g_faceArena = alloc_arena(FACE_ARENA_SIZE))) {
    printf("[TFLM] face arena 分配失败\n");
    return false;
  }
  if (g_faceInterp) { delete g_faceInterp; g_faceInterp = NULL; }
  int64_t t0 = esp_timer_get_time();
  g_faceInterp = new tflite::MicroInterpreter(tflite::GetModel(data), g_resolver, g_faceArena, FACE_ARENA_SIZE);
  TfLiteStatus st = g_faceInterp->AllocateTensors();
  int64_t t1 = esp_timer_get_time();
  printf("[TFLM] face(%u B%s) AllocateTensors=%d (%lld ms) arena_used=%u / %d\n",
         (unsigned)len, fromSd ? ", SD" : "", (int)st, (long long)((t1 - t0) / 1000),
         (unsigned)g_faceInterp->arena_used_bytes(), FACE_ARENA_SIZE);
  if (st != kTfLiteOk) return false;
  g_faceIn = g_faceInterp->input(0);
  g_faceReg = NULL; g_faceCls = NULL;
  for (int i = 0; i < 2; i++) {
    TfLiteTensor *o = g_faceInterp->output(i);
    if (o->dims->size >= 3 && o->dims->data[2] == 16) g_faceReg = o; else g_faceCls = o;
  }
  if (!g_faceIn || !g_faceReg || !g_faceCls) return false;
  if (g_faceInBytes == 0) g_faceInBytes = g_faceIn->bytes;
  else if (g_faceIn->bytes != g_faceInBytes) {
    printf("[TFLM] face 模型输入尺寸不匹配: %u != %u\n", (unsigned)g_faceIn->bytes, (unsigned)g_faceInBytes);
    return false;
  }
  return true;
}

static bool tflm_build_emo(const uint8_t *data, uint32_t len, bool fromSd) {
  if (!g_emoArena && !(g_emoArena = alloc_arena(EMO_ARENA_SIZE))) {
    printf("[TFLM] emo arena 分配失败\n");
    return false;
  }
  if (g_emoInterp) { delete g_emoInterp; g_emoInterp = NULL; }
  int64_t t0 = esp_timer_get_time();
  g_emoInterp = new tflite::MicroInterpreter(tflite::GetModel(data), g_resolver, g_emoArena, EMO_ARENA_SIZE);
  TfLiteStatus st = g_emoInterp->AllocateTensors();
  int64_t t1 = esp_timer_get_time();
  printf("[TFLM] emo(%u B%s) AllocateTensors=%d (%lld ms) arena_used=%u / %d\n",
         (unsigned)len, fromSd ? ", SD" : "", (int)st, (long long)((t1 - t0) / 1000),
         (unsigned)g_emoInterp->arena_used_bytes(), EMO_ARENA_SIZE);
  if (st != kTfLiteOk) return false;
  g_emoIn = g_emoInterp->input(0);
  g_emoOut = g_emoInterp->output(0);
  if (!g_emoIn || !g_emoOut) return false;
  if (g_emoInBytes == 0) g_emoInBytes = g_emoIn->bytes;
  else if (g_emoIn->bytes != g_emoInBytes) {
    printf("[TFLM] emo 模型输入尺寸不匹配: %u != %u\n", (unsigned)g_emoIn->bytes, (unsigned)g_emoInBytes);
    return false;
  }
  return true;
}

static bool tflm_init() {
  make_anchors();

  g_resolver.AddQuantize();
  g_resolver.AddDequantize();
  g_resolver.AddConv2D();
  g_resolver.AddDepthwiseConv2D();
  g_resolver.AddAdd();
  g_resolver.AddPad();
  g_resolver.AddMaxPool2D();
  g_resolver.AddAveragePool2D();
  g_resolver.AddReshape();
  g_resolver.AddConcatenation();
  g_resolver.AddMean();
  g_resolver.AddFullyConnected();
  g_resolver.AddSoftmax();

  if (!tflm_build_face(g_face_model_data, g_face_model_len, false)) return false;
  if (!tflm_build_emo(g_emotion_model_data, g_emotion_model_len, false)) return false;

  printf("[TFLM] face_in type=%d bytes=%u ; cls=%p reg=%p ; emo_in type=%d bytes=%u ; emo_out type=%d\n",
         (int)g_faceIn->type, (unsigned)g_faceIn->bytes, (void *)g_faceCls, (void *)g_faceReg,
         (int)g_emoIn->type, (unsigned)g_emoIn->bytes, (int)g_emoOut->type);
  return true;
}

// 读取 SD 卡文件到 PSRAM（外置模型用；失败返回 NULL）
static uint8_t *sd_read_file_psram(const char *path, size_t maxSize, size_t *outLen) {
  *outLen = 0;
  if (!g_sdMounted) return NULL;
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0 || (size_t)sz > maxSize) {
    printf("[MODEL] %s 大小异常 (%ld B)\n", path, sz);
    fclose(f);
    return NULL;
  }
  uint8_t *buf = (uint8_t *)heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) {
    printf("[MODEL] PSRAM 不足，无法读取 %s\n", path);
    fclose(f);
    return NULL;
  }
  size_t rd = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  if (rd != (size_t)sz) {
    printf("[MODEL] 读取 %s 不完整 (%u/%ld B)\n", path, (unsigned)rd, sz);
    free(buf);
    return NULL;
  }
  *outLen = (size_t)sz;
  return buf;
}

// 校验 FlatBuffer 格式（防止损坏/非模型文件导致崩溃）
static bool tflm_model_sane(const uint8_t *buf, size_t len) {
  flatbuffers::Verifier v(buf, len);
  return tflite::VerifyModelBuffer(v);
}

// 外置模型：若 /sdcard/models/face.tflite / emotion.tflite 存在且校验通过，就替换内置模型（开机时调用一次）
static void tflm_upgrade_from_sd(void) {
  if (!g_sdMounted) {
    printf("[MODEL] TF 卡未挂载：face / emo 使用内置模型\n");
    return;
  }
  {
    size_t len = 0;
    uint8_t *buf = sd_read_file_psram(SD_MODEL_DIR "/face.tflite", 1024 * 1024, &len);
    if (!buf) {
      printf("[MODEL] face 使用内置模型（未找到 models/face.tflite）\n");
    } else if (!tflm_model_sane(buf, len)) {
      printf("[MODEL] models/face.tflite 内容校验失败，回退内置模型\n");
      free(buf);
    } else if (tflm_build_face(buf, (uint32_t)len, true)) {
      g_faceModelBuf = buf;
      printf("[MODEL] face 使用 SD 外置模型 models/face.tflite（%u 字节）\n", (unsigned)len);
    } else {
      printf("[MODEL] models/face.tflite 与任务不匹配，回退内置模型\n");
      free(buf);
      if (!tflm_build_face(g_face_model_data, g_face_model_len, false)) printf("[MODEL] face 回退内置模型失败\n");
    }
  }
  {
    size_t len = 0;
    uint8_t *buf = sd_read_file_psram(SD_MODEL_DIR "/emotion.tflite", 1024 * 1024, &len);
    if (!buf) {
      printf("[MODEL] emo 使用内置模型（未找到 models/emotion.tflite）\n");
    } else if (!tflm_model_sane(buf, len)) {
      printf("[MODEL] models/emotion.tflite 内容校验失败，回退内置模型\n");
      free(buf);
    } else if (tflm_build_emo(buf, (uint32_t)len, true)) {
      g_emoModelBuf = buf;
      printf("[MODEL] emo 使用 SD 外置模型 models/emotion.tflite（%u 字节）\n", (unsigned)len);
    } else {
      printf("[MODEL] models/emotion.tflite 与任务不匹配，回退内置模型\n");
      free(buf);
      if (!tflm_build_emo(g_emotion_model_data, g_emotion_model_len, false)) printf("[MODEL] emo 回退内置模型失败\n");
    }
  }
}

// ============================================================================
// 10. 最新采样画面（JPEG，PSRAM）+ 采样状态
// ============================================================================
static uint8_t *g_snapBuf = NULL;
static size_t g_snapLen = 0;
static uint32_t g_snapSeq = 0;
static SemaphoreHandle_t g_snapMux = NULL;

static SemaphoreHandle_t g_stateMux = NULL;
static volatile int g_lastCode = -1;
static volatile float g_lastScore = 0.0f;
static volatile float g_lastFaceScore = 0.0f;
static volatile uint32_t g_emoEvents = 0;
static volatile int64_t g_lastSampleUs = -1;
static char g_lastTimeStr[16] = "-";
static uint32_t g_faceMs = 0, g_emoMs = 0, g_sampleMs = 0;
static volatile bool g_otaBusy = false;

static void set_snapshot(const uint8_t *jpg, size_t len) {
  if (!g_snapBuf || len == 0 || len > SNAP_MAX_BYTES) return;
  xSemaphoreTake(g_snapMux, portMAX_DELAY);
  memcpy(g_snapBuf, jpg, len);
  g_snapLen = len;
  g_snapSeq++;
  xSemaphoreGive(g_snapMux);
}

// ============================================================================
// 11. 人脸检测解码（锚框 + sigmoid + NMS）
// ============================================================================
struct FaceBox { float x1, y1, x2, y2, score; float area; };

static float box_iou(const FaceBox &a, const FaceBox &b) {
  float ix1 = fmaxf(a.x1, b.x1), iy1 = fmaxf(a.y1, b.y1);
  float ix2 = fminf(a.x2, b.x2), iy2 = fminf(a.y2, b.y2);
  float iw = ix2 - ix1, ih = iy2 - iy1;
  if (iw <= 0 || ih <= 0) return 0.0f;
  float inter = iw * ih;
  return inter / (a.area + b.area - inter + 1e-6f);
}

// 返回 NMS 后的人脸数；faces 按分数降序
static int detect_faces(FaceBox *faces, int maxFaces) {
  const float *cls = g_faceCls->data.f;
  const float *reg = g_faceReg->data.f;
  const int kMaxCand = 48;
  int candIdx[kMaxCand];
  float candScore[kMaxCand];
  int n = 0;

  for (int i = 0; i < ANCHORS; i++) {
    float raw = cls[i];
    float s = 1.0f / (1.0f + expf(-raw));
    if (s < FACE_THRESHOLD) continue;
    if (n < kMaxCand) {
      candIdx[n] = i; candScore[n] = s; n++;
    } else {
      int mi = 0;
      for (int k = 1; k < kMaxCand; k++) if (candScore[k] < candScore[mi]) mi = k;
      if (s > candScore[mi]) { candIdx[mi] = i; candScore[mi] = s; }
    }
  }
  // 按分数降序插入排序
  for (int i = 1; i < n; i++) {
    int ti = candIdx[i]; float ts = candScore[i];
    int j = i - 1;
    while (j >= 0 && candScore[j] < ts) { candIdx[j + 1] = candIdx[j]; candScore[j + 1] = candScore[j]; j--; }
    candIdx[j + 1] = ti; candScore[j + 1] = ts;
  }

  bool used[kMaxCand] = {false};
  int outN = 0;
  for (int i = 0; i < n && outN < maxFaces; i++) {
    if (used[i]) continue;
    int a = candIdx[i];
    const float *r = reg + a * 16;
    float xc = r[0] / 128.0f + g_ax[a];
    float yc = r[1] / 128.0f + g_ay[a];
    float w = r[2] / 128.0f;
    float h = r[3] / 128.0f;
    float x1 = xc - w * 0.5f, y1 = yc - h * 0.5f, x2 = xc + w * 0.5f, y2 = yc + h * 0.5f;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > 1) x2 = 1;
    if (y2 > 1) y2 = 1;
    float pw = (x2 - x1) * CAM_W, ph = (y2 - y1) * CAM_H;
    if (pw < FACE_MIN_PIXELS || ph < FACE_MIN_PIXELS) continue;
    FaceBox fb = { x1, y1, x2, y2, candScore[i], (x2 - x1) * (y2 - y1) };
    faces[outN++] = fb;
    for (int j = i + 1; j < n; j++) {
      if (used[j]) continue;
      int b = candIdx[j];
      const float *rb = reg + b * 16;
      float bxc = rb[0] / 128.0f + g_ax[b];
      float byc = rb[1] / 128.0f + g_ay[b];
      float bw = rb[2] / 128.0f, bh = rb[3] / 128.0f;
      FaceBox ob = { bxc - bw * 0.5f, byc - bh * 0.5f, bxc + bw * 0.5f, byc + bh * 0.5f, candScore[j], bw * bh };
      if (box_iou(fb, ob) > FACE_NMS_IOU) used[j] = true;
    }
  }
  return outN;
}

// ============================================================================
// 12. 采样：取帧 → 检测 → 分类 → 统计 → 串口 → 存图
// ============================================================================
static void emit_emo(int code, float score) {
  if (code < 0 || code > EMO_MAX) return;
  if (score < 0) score = 0;
  if (score > 1) score = 1;
  g_lastCode = code;
  g_lastScore = score;
  g_emoEvents = g_emoEvents + 1;
  printf("EMO:%02d,%s,%.2f\n", code, emo_name(code), score);
}

// 每次采样写 SD 卡：采样图 emo/YYYYMMDD/HH/HHMMSS_seq.jpg + 明细追加 emo/YYYYMMDD.csv（未插卡自动跳过）
static void sd_log_sample(int code, float score, float faceScore, int faceCount,
                          uint32_t faceMs, uint32_t emoMs, uint32_t prepMs, uint32_t totalMs,
                          const uint8_t *jpg, size_t jpgLen) {
  if (!g_sdMounted) return;
  time_t now = time(nullptr);
  const bool timeOk = (now >= 1700000000);

  uint32_t day = g_day ? g_day : current_day();
  if (day == 0) day = 19700101;

  char hourName[8], hmsFile[16], hmsCsv[12];
  if (timeOk) {
    struct tm tmv;
    localtime_r(&now, &tmv);
    snprintf(hourName, sizeof(hourName), "%02d", tmv.tm_hour);
    strftime(hmsFile, sizeof(hmsFile), "%H%M%S", &tmv);
    strftime(hmsCsv, sizeof(hmsCsv), "%H:%M:%S", &tmv);
  } else {
    uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000);
    snprintf(hourName, sizeof(hourName), "%02lu", (unsigned long)((up / 3600) % 24));
    snprintf(hmsFile, sizeof(hmsFile), "T%06lu", (unsigned long)(up % 1000000));
    snprintf(hmsCsv, sizeof(hmsCsv), "-");
  }

  char dateRel[32], dateDir[48], hourDir[64];
  snprintf(dateRel, sizeof(dateRel), "emo/%08lu", (unsigned long)day);
  snprintf(dateDir, sizeof(dateDir), "/sdcard/%s", dateRel);
  snprintf(hourDir, sizeof(hourDir), "%s/%s", dateDir, hourName);

  const unsigned long seq = (unsigned long)g_emoEvents;

  // 1) 采样图
  bool imgOk = false;
  char imgRel[84] = "";
  if (jpg && jpgLen > 0) {
    snprintf(imgRel, sizeof(imgRel), "%s/%s/%s_%05lu.jpg", dateRel, hourName, hmsFile, seq);
    sd_mkdir_all(hourDir);
    char imgPath[128];
    snprintf(imgPath, sizeof(imgPath), "/sdcard/%s", imgRel);
    FILE *f = fopen(imgPath, "wb");
    if (f) {
      imgOk = (fwrite(jpg, 1, jpgLen, f) == jpgLen);
      fclose(f);
    }
    if (!imgOk) imgRel[0] = 0;
  }

  // 2) 明细 CSV（按天一个文件，首次创建写 BOM + 表头）
  char tempS[16] = "";
  float temp = chip_temp_c();
  if (!isnan(temp)) snprintf(tempS, sizeof(tempS), "%.1f", (double)temp);
  static const char *CSV_HDR =
      "\xEF\xBB\xBF" "seq,date,time,epoch,code,label,score,face,faces,faceMs,emoMs,prepMs,totalMs,temp,img\r\n";
  char line[320];
  int ln = snprintf(line, sizeof(line), "%lu,%08lu,%s,%ld,%d,%s,%.2f,%.2f,%d,%u,%u,%u,%u,%s,%s\r\n",
                    seq, (unsigned long)day, hmsCsv, (long)now, code, emo_name(code),
                    (double)score, (double)faceScore, faceCount,
                    (unsigned)faceMs, (unsigned)emoMs, (unsigned)prepMs, (unsigned)totalMs,
                    tempS, imgRel);
  if (ln > 0) {
    char csvPath[64];
    snprintf(csvPath, sizeof(csvPath), "/sdcard/emo/%08lu.csv", (unsigned long)day);
    sd_mkdir_all(SD_EMO_DIR);
    FILE *cf = fopen(csvPath, "a");
    if (cf) {
      fseek(cf, 0, SEEK_END);
      if (ftell(cf) == 0) fputs(CSV_HDR, cf);
      fputs(line, cf);
      fclose(cf);
    }
  }
}

static void sample_once() {
  int64_t tStart = esp_timer_get_time();

  static uint8_t emoGray[48 * 48];
  static FaceBox faces[4];
  int faceCount = 0;
  FaceBox mainFace = {0, 0, 0, 0, 0, 0};
  bool hasFace = false;
  uint32_t prepMs = 0;

  // ---- 取帧：拷到工作缓冲 + 生成快照 JPEG，然后立刻归还摄像头缓冲 ----
  xSemaphoreTake(g_camMux, portMAX_DELAY);
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    xSemaphoreGive(g_camMux);
    printf("[SAM] 取帧失败\n");
    return;
  }
  if (fb->format != PIXFORMAT_RGB565 || fb->width != CAM_W || fb->height != CAM_H) {
    printf("[SAM] 帧格式异常 fmt=%d %ux%u\n", (int)fb->format, (unsigned)fb->width, (unsigned)fb->height);
    esp_camera_fb_return(fb);
    xSemaphoreGive(g_camMux);
    return;
  }
  int64_t tA = esp_timer_get_time();
  memcpy(g_frameBuf, fb->buf, (size_t)CAM_W * CAM_H * 2);
  uint8_t *jpg = NULL;
  size_t jpgLen = 0;
  if (frame2jpg(fb, 80, &jpg, &jpgLen)) {
    if (jpg) set_snapshot(jpg, jpgLen);   // 快照留着，采样结束后写 SD 卡再释放
  }
  esp_camera_fb_return(fb);
  xSemaphoreGive(g_camMux);
  prepMs = (uint32_t)((esp_timer_get_time() - tA) / 1000);

  // ---- 人脸检测 ----
  preprocess_face(g_frameBuf, g_faceIn->data.f);
  int64_t t0 = esp_timer_get_time();
  TfLiteStatus fst = g_faceInterp->Invoke();
  uint32_t faceMs = (uint32_t)((esp_timer_get_time() - t0) / 1000);
  float bestFaceScore = 0.0f;
  if (fst != kTfLiteOk) {
    printf("[SAM] face Invoke 失败 st=%d\n", (int)fst);
  }
  faceCount = (fst == kTfLiteOk) ? detect_faces(faces, 4) : 0;
  for (int i = 0; i < faceCount; i++) {
    if (faces[i].score > bestFaceScore) bestFaceScore = faces[i].score;
    if (!hasFace || faces[i].area > mainFace.area) { mainFace = faces[i]; hasFace = true; }
  }

  // ---- 表情分类（主脸 = NMS 后面积最大的脸）----
  int code = EMO_NONE;
  float score = 0.0f;
  uint32_t emoMs = 0;
  char probStr[112] = {0};
  TfLiteStatus est = kTfLiteOk;
  if (hasFace) {
    int64_t te = esp_timer_get_time();
    preprocess_emotion(g_frameBuf, mainFace.x1, mainFace.y1, mainFace.x2, mainFace.y2, emoGray);
    memcpy(g_emoIn->data.uint8, emoGray, 48 * 48);
    est = g_emoInterp->Invoke();
    emoMs = (uint32_t)((esp_timer_get_time() - te) / 1000);
    if (est == kTfLiteOk) {
      const float *p = g_emoOut->data.f;
      int top = 0;
      for (int i = 1; i < 7; i++) if (p[i] > p[top]) top = i;
      code = PUPIL_TO_CODE[top];
      score = p[top];
      snprintf(probStr, sizeof(probStr), "sur=%.2f fear=%.2f dis=%.2f hap=%.2f sad=%.2f ang=%.2f neu=%.2f",
               (double)p[0], (double)p[1], (double)p[2], (double)p[3], (double)p[4], (double)p[5], (double)p[6]);
    } else {
      printf("[SAM] emo Invoke 失败 st=%d\n", (int)est);
    }
  }

  // ---- 统计（NONE 不计入）----
  uint32_t day = g_pageDay;
  if (day == 0) day = day_from_rtc();
  if (day) stats_ensure_day(day);
  if (code == EMO_NONE) {
    g_noneSamples++;
  } else {
    g_counts[code]++;
    g_total++;
  }
  stats_save();

  int64_t tEnd = esp_timer_get_time();
  uint32_t totalMs = (uint32_t)((tEnd - tStart) / 1000);

  // ---- 记录状态（给 /status）----
  char tstr[16] = "-";
  time_t nowSec = time(nullptr);
  if (nowSec > 1700000000) {
    struct tm tmv;
    localtime_r(&nowSec, &tmv);
    strftime(tstr, sizeof(tstr), "%H:%M:%S", &tmv);
  }
  xSemaphoreTake(g_stateMux, portMAX_DELAY);
  g_faceMs = faceMs;
  g_emoMs = emoMs;
  g_sampleMs = totalMs;
  g_lastFaceScore = bestFaceScore;
  strncpy(g_lastTimeStr, tstr, sizeof(g_lastTimeStr) - 1);
  g_lastTimeStr[sizeof(g_lastTimeStr) - 1] = 0;
  g_lastSampleUs = tEnd;
  xSemaphoreGive(g_stateMux);

  // ---- 串口输出：保持旧版格式 + 一行调试明细 ----
  emit_emo(code, score);
  if (hasFace) {
    printf("[SAM] faces=%d faceScore=%.2f box=(%d,%d)-(%d,%d)px faceMs=%u emoMs=%u prepMs=%u totalMs=%u | %s\n",
           faceCount, (double)bestFaceScore,
           (int)(mainFace.x1 * CAM_W), (int)(mainFace.y1 * CAM_H),
           (int)(mainFace.x2 * CAM_W), (int)(mainFace.y2 * CAM_H),
           (unsigned)faceMs, (unsigned)emoMs, (unsigned)prepMs, (unsigned)totalMs, probStr);
  } else {
    printf("[SAM] faces=0 bestFaceScore=%.2f faceMs=%u prepMs=%u totalMs=%u\n",
           (double)bestFaceScore, (unsigned)faceMs, (unsigned)prepMs, (unsigned)totalMs);
  }

  // ---- SD 卡：采样图 + 当日 CSV（未插卡自动跳过）----
  sd_log_sample(code, score, bestFaceScore, faceCount, faceMs, emoMs, prepMs, totalMs, jpg, jpgLen);
  if (jpg) { free(jpg); jpg = NULL; }
}

static void sampler_task(void *arg) {
  (void)arg;
  vTaskDelay(pdMS_TO_TICKS(1500));   // 等摄像头/网页服务稳定
  while (true) {
    if (g_otaBusy) {
      vTaskDelay(pdMS_TO_TICKS(300));
      continue;
    }
    int64_t t0 = esp_timer_get_time();
    sample_once();
    int64_t elapsed = esp_timer_get_time() - t0;
    int64_t waitUs = SAMPLE_PERIOD_US - elapsed;
    if (waitUs < 50000) waitUs = 50000;
    vTaskDelay(pdMS_TO_TICKS(waitUs / 1000));
  }
}

// ============================================================================
// 13. 实时 JPEG 抓取（用于 /capture 兜底与 /stream）
// ============================================================================
static bool live_jpeg(uint8_t **out, size_t *outLen) {
  *out = NULL; *outLen = 0;
  xSemaphoreTake(g_camMux, portMAX_DELAY);
  camera_fb_t *fb = esp_camera_fb_get();
  bool ok = false;
  if (fb) {
    ok = frame2jpg(fb, 80, out, outLen);
    esp_camera_fb_return(fb);
  }
  xSemaphoreGive(g_camMux);
  return ok && *out && *outLen > 0;
}

// ============================================================================
// 14. 网页与接口
// ============================================================================
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static esp_err_t index_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, index_html_start, index_html_end - index_html_start);
}

static esp_err_t json_headers(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return ESP_OK;
}

static uint32_t query_day(httpd_req_t *req) {
  char query[96] = {0}, val[24] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (httpd_query_key_value(query, "d", val, sizeof(val)) == ESP_OK) {
      uint32_t d = day_parse(val);
      if (d) g_pageDay = d;
      return d;
    }
  }
  return 0;
}

// GET /status?d=YYYYMMDD
static esp_err_t status_handler(httpd_req_t *req) {
  uint32_t dq = query_day(req);
  uint32_t day = dq ? dq : current_day();
  if (day) stats_ensure_day(day);

  char stats[384] = {0};
  stats_json(stats, sizeof(stats));

  int code = g_lastCode < 0 ? EMO_NONE : g_lastCode;
  int64_t lastUs = g_lastSampleUs;
  int32_t age = lastUs < 0 ? -1 : (int32_t)((esp_timer_get_time() - lastUs) / 1000000);

  char tstr[16];
  xSemaphoreTake(g_stateMux, portMAX_DELAY);
  strncpy(tstr, g_lastTimeStr, sizeof(tstr));
  tstr[sizeof(tstr) - 1] = 0;
  uint32_t faceMs = g_faceMs, emoMs = g_emoMs, sampleMs = g_sampleMs;
  float faceScore = g_lastFaceScore;
  xSemaphoreGive(g_stateMux);

  float t = chip_temp_c();
  char temp[24];
  if (isnan(t)) snprintf(temp, sizeof(temp), "null");
  else          snprintf(temp, sizeof(temp), "%.1f", (double)t);

  // TF 卡容量（字节）：已挂载则按需刷新（最多 3 秒查一次）
  sd_refresh(false);
  char sd[192];
  if (g_sdMounted && g_sdOk) {
    double pct = g_sdTotal ? (100.0 * (double)g_sdUsed / (double)g_sdTotal) : 0.0;
    snprintf(sd, sizeof(sd),
             "\"sdOk\":1,\"sdTotal\":%llu,\"sdUsed\":%llu,\"sdFree\":%llu,\"sdPct\":%.1f,\"sdCardMB\":%lu",
             (unsigned long long)g_sdTotal, (unsigned long long)g_sdUsed,
             (unsigned long long)g_sdFree, pct, (unsigned long)g_sdCardMB);
  } else {
    snprintf(sd, sizeof(sd), "\"sdOk\":0,\"sdTotal\":0,\"sdUsed\":0,\"sdFree\":0,\"sdPct\":0,\"sdCardMB\":%lu",
             (unsigned long)g_sdCardMB);
  }

  int rssi = 0;
  wifi_mode_t wm = WIFI_MODE_NULL;
  esp_wifi_get_mode(&wm);
  const char *modeStr = (wm == WIFI_MODE_AP) ? "AP" : "STA";
  if (wm == WIFI_MODE_STA || wm == WIFI_MODE_APSTA) {
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;
  }

  char resp[1280];
  int n = snprintf(resp, sizeof(resp),
                   "{\"code\":%d,\"label\":\"%s\",\"score\":%.2f,\"events\":%lu,\"uptime\":%lu,"
                   "\"none\":%lu,\"face\":%.2f,\"faceMs\":%u,\"emoMs\":%u,\"sampleMs\":%u,"
                   "\"last\":\"%s\",\"age\":%ld,\"temp\":%s,\"epoch\":%ld,"
                   "\"heap\":%u,\"psram\":%u,\"rssi\":%d,\"mode\":\"%s\",\"ver\":\"%s\",%s,%s}",
                   code, emo_name(code), (double)g_lastScore,
                   (unsigned long)g_emoEvents, (unsigned long)(esp_timer_get_time() / 1000000),
                   (unsigned long)g_noneSamples, (double)faceScore,
                   (unsigned)faceMs, (unsigned)emoMs, (unsigned)sampleMs,
                   tstr, (long)age, temp, (long)time(nullptr),
                   (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                   rssi, modeStr, FW_VER, stats, sd);
  json_headers(req);
  return httpd_resp_send(req, resp, n);
}

// GET /reset?d=YYYYMMDD
static esp_err_t reset_handler(httpd_req_t *req) {
  uint32_t dq = query_day(req);
  uint32_t day = dq ? dq : current_day();
  stats_clear(day);

  char stats[384] = {0}, resp[512];
  stats_json(stats, sizeof(stats));
  int n = snprintf(resp, sizeof(resp), "{\"ok\":true,%s}", stats);
  json_headers(req);
  return httpd_resp_send(req, resp, n);
}

// GET /emo —— 旧接口（浏览器回传代号），板端独立版已不再需要
static esp_err_t emo_deprecated_handler(httpd_req_t *req) {
  json_headers(req);
  httpd_resp_set_status(req, "410 Gone");
  return httpd_resp_send(req,
      "{\"ok\":false,\"err\":\"deprecated: recognition runs on-board now; use /status\"}",
      HTTPD_RESP_USE_STRLEN);
}

// GET /capture 或 /capture.jpg：最新一次采样的画面（还没有采样时现场抓一张）
static esp_err_t capture_handler(httpd_req_t *req) {
  bool attachment = (strstr(req->uri, "download") != NULL);
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Content-Disposition",
                     attachment ? "attachment; filename=OV5640_photo.jpg" : "inline; filename=capture.jpg");

  xSemaphoreTake(g_snapMux, portMAX_DELAY);
  if (g_snapLen > 0) {
    esp_err_t res = httpd_resp_send(req, (const char *)g_snapBuf, g_snapLen);
    xSemaphoreGive(g_snapMux);
    return res;
  }
  xSemaphoreGive(g_snapMux);

  uint8_t *jpg = NULL;
  size_t jpgLen = 0;
  if (!live_jpeg(&jpg, &jpgLen)) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_send(req, "camera busy", HTTPD_RESP_USE_STRLEN);
  }
  esp_err_t res = httpd_resp_send(req, (const char *)jpg, jpgLen);
  free(jpg);
  return res;
}

// GET /stream：MJPEG 实时画面（页面点「实时画面」时使用；会独占 :80，页面状态查询走 :81）
static esp_err_t stream_handler(httpd_req_t *req) {
  static const char *BOUNDARY = "\r\n--123456789000000000000987654321\r\n";
  static const char *PART_HDR = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";
  httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=123456789000000000000987654321");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  char part_buf[96];
  while (!g_otaBusy) {
    uint8_t *jpg = NULL;
    size_t jpgLen = 0;
    if (!live_jpeg(&jpg, &jpgLen)) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    size_t hlen = snprintf(part_buf, sizeof(part_buf), PART_HDR, (unsigned)jpgLen);
    esp_err_t res = httpd_resp_send_chunk(req, BOUNDARY, strlen(BOUNDARY));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, part_buf, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)jpg, jpgLen);
    free(jpg);
    if (res != ESP_OK) break;     // 浏览器已断开
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  return ESP_OK;
}

// POST /update：网页固件更新（OTA），无密码；写入另一个 OTA 分区，校验通过后重启切换
static uint8_t g_otaBuf[4096];

static esp_err_t ota_reply(httpd_req_t *req, const char *status, const char *json) {
  httpd_resp_set_status(req, status);
  json_headers(req);
  return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t ota_handler(httpd_req_t *req) {
  if (g_otaBusy) return ota_reply(req, "409 Conflict", "{\"ok\":false,\"err\":\"ota busy\"}");
  size_t total = req->content_len;
  if (total == 0)       return ota_reply(req, "400 Bad Request", "{\"ok\":false,\"err\":\"empty body\"}");
  if (total > 0x300000) return ota_reply(req, "400 Bad Request", "{\"ok\":false,\"err\":\"file too large\"}");

  const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
  if (part == NULL) return ota_reply(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"no ota partition\"}");
  if (total > part->size) return ota_reply(req, "400 Bad Request", "{\"ok\":false,\"err\":\"file too large\"}");

  g_otaBusy = true;
  printf("[OTA] 开始接收固件: %u 字节 -> 分区 %s (0x%lx)\n", (unsigned)total, part->label, (unsigned long)part->address);

  esp_ota_handle_t handle = 0;
  esp_err_t err = esp_ota_begin(part, OTA_SIZE_UNKNOWN, &handle);
  if (err != ESP_OK) {
    printf("[OTA] esp_ota_begin 失败: %s\n", esp_err_to_name(err));
    g_otaBusy = false;
    return ota_reply(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"begin failed\"}");
  }

  size_t received = 0;
  int timeouts = 0;
  bool writeErr = false;
  while (received < total) {
    size_t remain = total - received;
    int want = (int)(remain < sizeof(g_otaBuf) ? remain : sizeof(g_otaBuf));
    int r = httpd_req_recv(req, (char *)g_otaBuf, want);
    if (r == HTTPD_SOCK_ERR_TIMEOUT) {
      if (++timeouts > 12) break;      // 连续约 60 秒收不到数据，放弃
      continue;
    }
    if (r <= 0) break;                 // 客户端断开
    timeouts = 0;
    err = esp_ota_write(handle, g_otaBuf, (size_t)r);
    if (err != ESP_OK) {
      printf("[OTA] esp_ota_write 失败: %s\n", esp_err_to_name(err));
      writeErr = true;
      break;
    }
    received += (size_t)r;
    if ((received & 0x1FFFF) < (size_t)r) {
      printf("[OTA] 已写入 %u / %u 字节\n", (unsigned)received, (unsigned)total);
    }
  }

  if (writeErr || received != total) {
    esp_ota_abort(handle);
    g_otaBusy = false;
    printf("[OTA] 接收/写入未完成: %u / %u 字节\n", (unsigned)received, (unsigned)total);
    return ota_reply(req, "500 Internal Server Error",
                     received == total ? "{\"ok\":false,\"err\":\"write failed\"}" : "{\"ok\":false,\"err\":\"incomplete\"}");
  }
  err = esp_ota_end(handle);          // 校验镜像（magic/校验和/可启动）
  if (err != ESP_OK) {
    g_otaBusy = false;
    printf("[OTA] 固件校验失败: %s\n", esp_err_to_name(err));
    return ota_reply(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"verify failed\"}");
  }
  err = esp_ota_set_boot_partition(part);
  if (err != ESP_OK) {
    g_otaBusy = false;
    printf("[OTA] 切换启动分区失败: %s\n", esp_err_to_name(err));
    return ota_reply(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"set boot failed\"}");
  }

  printf("[OTA] 固件写入成功（%u 字节），即将重启\n", (unsigned)received);
  char resp[64];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"size\":%u}", (unsigned)received);
  json_headers(req);
  httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
  vTaskDelay(pdMS_TO_TICKS(600));     // 给响应留出发送时间
  esp_restart();
  return ESP_OK;
}

// GET /diag：网络诊断（结果打印到串口）
static void net_diag(void);
static esp_err_t diag_handler(httpd_req_t *req) {
  net_diag();
  json_headers(req);
  return httpd_resp_send(req, "{\"ok\":true,\"msg\":\"see serial log\"}", HTTPD_RESP_USE_STRLEN);
}

// ---------- TF 卡文件浏览 / 下载 / 上传（网页「存储卡文件」用） ----------
static void url_decode(const char *src, char *dst, size_t dstSize) {
  if (!dstSize) return;
  size_t o = 0;
  for (const char *p = src; *p && o + 1 < dstSize; p++) {
    if (*p == '%' && p[1] && p[2]) {
      char hex[3] = { p[1], p[2], 0 };
      char *endp = NULL;
      long v = strtol(hex, &endp, 16);
      if (endp && *endp == 0) { dst[o++] = (char)v; p += 2; continue; }
    }
    dst[o++] = *p;
  }
  dst[o] = 0;
}

static void json_escape(const char *src, char *dst, size_t dstSize) {
  if (!dstSize) return;
  size_t o = 0;
  for (const char *p = src; *p && o + 2 < dstSize; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
    else if (c < 0x20) { o += (size_t)snprintf(dst + o, dstSize - o, "\\u%04x", c); }
    else dst[o++] = (char)c;
  }
  dst[o] = 0;
}

// 取 URL query 参数并做 %XX 解码；找到返回 true
static bool query_param(httpd_req_t *req, const char *key, char *out, size_t outSize) {
  char query[256] = {0}, raw[200] = {0};
  out[0] = 0;
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return false;
  if (httpd_query_key_value(query, key, raw, sizeof(raw)) != ESP_OK) return false;
  url_decode(raw, out, outSize);
  return true;
}

// 相对路径合法性检查：只允许 字母数字 . _ - /，禁止 .. 与绝对路径；多余的 / 归并
static bool sd_path_ok(const char *in, char *out, size_t outSize) {
  if (!in || !outSize) return false;
  size_t o = 0;
  out[0] = 0;
  for (const char *p = in; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '\\') c = '/';
    if (!(isalnum(c) || c == '/' || c == '.' || c == '_' || c == '-')) return false;
    if (c == '/' && (o == 0 || out[o - 1] == '/')) continue;
    if (o + 1 >= outSize) return false;
    out[o++] = (char)c;
  }
  while (o > 0 && out[o - 1] == '/') out[--o] = 0;
  out[o] = 0;
  if (strstr(out, "..")) return false;
  return true;
}

static esp_err_t sd_json_err(httpd_req_t *req, const char *status, const char *msg) {
  char resp[192], esc[128];
  json_escape(msg, esc, sizeof(esc));
  snprintf(resp, sizeof(resp), "{\"ok\":false,\"err\":\"%s\"}", esc);
  httpd_resp_set_status(req, status);
  json_headers(req);
  return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

static const char *mime_of(const char *path) {
  const char *dot = strrchr(path, '.');
  if (!dot) return "application/octet-stream";
  if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) return "image/jpeg";
  if (!strcasecmp(dot, ".csv")) return "text/csv; charset=utf-8";
  if (!strcasecmp(dot, ".json")) return "application/json";
  if (!strcasecmp(dot, ".txt") || !strcasecmp(dot, ".log")) return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

// GET /sd/list?path=emo/20261229 —— 目录列表（JSON；先目录后文件）
static esp_err_t sd_list_handler(httpd_req_t *req) {
  if (!g_sdMounted) return sd_json_err(req, "503 Service Unavailable", "sd not mounted");
  char qv[180] = {0}, rel[128] = {0}, full[192];
  query_param(req, "path", qv, sizeof(qv));
  if (qv[0]) {
    if (!sd_path_ok(qv, rel, sizeof(rel))) return sd_json_err(req, "400 Bad Request", "bad path");
    snprintf(full, sizeof(full), SD_ROOT "/%s", rel);
  } else {
    snprintf(full, sizeof(full), SD_ROOT);
  }
  struct stat st;
  if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) return sd_json_err(req, "404 Not Found", "not a directory");

  json_headers(req);
  char buf[384], escRel[256];
  json_escape(rel, escRel, sizeof(escRel));
  int n = snprintf(buf, sizeof(buf), "{\"ok\":true,\"path\":\"%s\",\"entries\":[", escRel);
  if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) return ESP_OK;

  int count = 0;
  for (int pass = 0; pass < 2; pass++) {   // pass 0 目录，pass 1 文件
    DIR *d = opendir(full);
    if (!d) break;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
      char fp[480];
      snprintf(fp, sizeof(fp), "%s/%s", full, de->d_name);
      struct stat est;
      if (stat(fp, &est) != 0) continue;
      bool isDir = S_ISDIR(est.st_mode);
      if ((pass == 0) != isDir) continue;
      char nameEsc[256];
      json_escape(de->d_name, nameEsc, sizeof(nameEsc));
      n = snprintf(buf, sizeof(buf), "%s{\"name\":\"%s\",\"dir\":%d,\"size\":%llu,\"mtime\":%ld}",
                   count ? "," : "", nameEsc, isDir ? 1 : 0,
                   (unsigned long long)(isDir ? 0 : (uint64_t)est.st_size), (long)est.st_mtime);
      if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) { closedir(d); return ESP_OK; }
      count++;
    }
    closedir(d);
  }
  httpd_resp_send_chunk(req, "]}", 2);
  httpd_resp_send_chunk(req, NULL, 0);
  return ESP_OK;
}

// GET /sd/file?path=emo/20261229.csv[&dl=1] —— 查看 / 下载文件
static esp_err_t sd_file_handler(httpd_req_t *req) {
  if (!g_sdMounted) return sd_json_err(req, "503 Service Unavailable", "sd not mounted");
  char qv[180] = {0}, rel[128] = {0};
  if (!query_param(req, "path", qv, sizeof(qv)) || !sd_path_ok(qv, rel, sizeof(rel)) || !rel[0])
    return sd_json_err(req, "400 Bad Request", "bad path");
  char full[192];
  snprintf(full, sizeof(full), SD_ROOT "/%s", rel);
  struct stat st;
  if (stat(full, &st) != 0 || S_ISDIR(st.st_mode)) return sd_json_err(req, "404 Not Found", "file not found");
  FILE *f = fopen(full, "rb");
  if (!f) return sd_json_err(req, "500 Internal Server Error", "open failed");

  char dlv[8] = {0};
  bool dl = query_param(req, "dl", dlv, sizeof(dlv)) && dlv[0] == '1';
  const char *base = strrchr(rel, '/');
  base = base ? base + 1 : rel;
  char disp[192];
  snprintf(disp, sizeof(disp), "%s; filename=\"%s\"", dl ? "attachment" : "inline", base);
  httpd_resp_set_type(req, mime_of(full));
  httpd_resp_set_hdr(req, "Content-Disposition", disp);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  static char fbuf[4096];               // :80 的处理函数串行执行，用静态缓冲省栈
  size_t rd;
  while ((rd = fread(fbuf, 1, sizeof(fbuf), f)) > 0) {
    if (httpd_resp_send_chunk(req, fbuf, rd) != ESP_OK) break;
  }
  fclose(f);
  httpd_resp_send_chunk(req, NULL, 0);
  return ESP_OK;
}

// POST /sd/upload?path=models/face.tflite —— 上传文件到 TF 卡（body 为文件二进制，最大 4MB）
#define SD_UPLOAD_MAX (4 * 1024 * 1024)
static esp_err_t sd_upload_handler(httpd_req_t *req) {
  if (!g_sdMounted) return sd_json_err(req, "503 Service Unavailable", "sd not mounted");
  char qv[180] = {0}, rel[128] = {0};
  if (!query_param(req, "path", qv, sizeof(qv)) || !sd_path_ok(qv, rel, sizeof(rel)) || !rel[0])
    return sd_json_err(req, "400 Bad Request", "bad path");
  size_t total = req->content_len;
  if (total == 0) return sd_json_err(req, "400 Bad Request", "empty body");
  if (total > SD_UPLOAD_MAX) return sd_json_err(req, "400 Bad Request", "file too large (max 4MB)");

  char full[160], tmp[176], dir[160];
  snprintf(full, sizeof(full), SD_ROOT "/%s", rel);
  snprintf(tmp, sizeof(tmp), "%s.uploading", full);
  snprintf(dir, sizeof(dir), "%s", full);
  char *slash = strrchr(dir, '/');
  if (slash) { *slash = 0; sd_mkdir_all(dir); }

  FILE *f = fopen(tmp, "wb");
  if (!f) return sd_json_err(req, "500 Internal Server Error", "create file failed");
  static char ubuf[4096];
  size_t received = 0;
  int timeouts = 0;
  bool ok = true;
  while (received < total) {
    size_t remain = total - received;
    int want = (int)(remain < sizeof(ubuf) ? remain : sizeof(ubuf));
    int r = httpd_req_recv(req, ubuf, want);
    if (r == HTTPD_SOCK_ERR_TIMEOUT) { if (++timeouts > 12) { ok = false; break; } continue; }
    if (r <= 0) { ok = false; break; }
    timeouts = 0;
    if (fwrite(ubuf, 1, (size_t)r, f) != (size_t)r) { ok = false; break; }
    received += (size_t)r;
  }
  fclose(f);
  if (!ok || received != total) {
    remove(tmp);
    return sd_json_err(req, "500 Internal Server Error", "upload incomplete");
  }
  remove(full);
  if (rename(tmp, full) != 0) {
    remove(tmp);
    return sd_json_err(req, "500 Internal Server Error", "rename failed");
  }
  sd_refresh(true);
  printf("[SD] 上传文件 %s（%u 字节）\n", rel, (unsigned)total);
  char resp[320], escRel[160];
  json_escape(rel, escRel, sizeof(escRel));
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"path\":\"%s\",\"size\":%u}", escRel, (unsigned)total);
  json_headers(req);
  return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

static httpd_handle_t start_data_server() {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 80;
  cfg.ctrl_port = 32768;
  cfg.max_open_sockets = 4;
  cfg.max_uri_handlers = 12;          // 默认只有 8 个，本版 :80 注册了 11 个
  cfg.lru_purge_enable = true;
  cfg.stack_size = 10240;             // OTA / 图片 / JSON 需要较深栈

  httpd_handle_t h = NULL;
  if (httpd_start(&h, &cfg) != ESP_OK) {
    printf("[HTTP] :80 启动失败\n");
    return NULL;
  }
  httpd_uri_t u_index    = { "/",           HTTP_GET,  index_handler,     NULL };
  httpd_uri_t u_status   = { "/status",     HTTP_GET,  status_handler,    NULL };
  httpd_uri_t u_capture  = { "/capture",    HTTP_GET,  capture_handler,   NULL };
  httpd_uri_t u_capture2 = { "/capture.jpg",HTTP_GET,  capture_handler,   NULL };
  httpd_uri_t u_download = { "/download",   HTTP_GET,  capture_handler,   NULL };
  httpd_uri_t u_stream   = { "/stream",     HTTP_GET,  stream_handler,    NULL };
  httpd_uri_t u_update   = { "/update",     HTTP_POST, ota_handler,       NULL };
  httpd_uri_t u_diag     = { "/diag",       HTTP_GET,  diag_handler,      NULL };
  httpd_uri_t u_sdlist   = { "/sd/list",    HTTP_GET,  sd_list_handler,   NULL };
  httpd_uri_t u_sdfile   = { "/sd/file",    HTTP_GET,  sd_file_handler,   NULL };
  httpd_uri_t u_sdupload = { "/sd/upload",  HTTP_POST, sd_upload_handler, NULL };
  httpd_register_uri_handler(h, &u_index);
  httpd_register_uri_handler(h, &u_status);
  httpd_register_uri_handler(h, &u_capture);
  httpd_register_uri_handler(h, &u_capture2);
  httpd_register_uri_handler(h, &u_download);
  httpd_register_uri_handler(h, &u_stream);
  httpd_register_uri_handler(h, &u_update);
  httpd_register_uri_handler(h, &u_diag);
  httpd_register_uri_handler(h, &u_sdlist);
  httpd_register_uri_handler(h, &u_sdfile);
  httpd_register_uri_handler(h, &u_sdupload);
  printf("[HTTP] 数据通道已启动: :80（页面 / 图片 / 实时流 / OTA / status / SD 文件浏览）\n");
  return h;
}

static httpd_handle_t start_ctrl_server() {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 81;
  cfg.ctrl_port = 32769;
  cfg.max_open_sockets = 4;
  cfg.lru_purge_enable = true;
  cfg.stack_size = 8192;

  httpd_handle_t h = NULL;
  if (httpd_start(&h, &cfg) != ESP_OK) {
    printf("[HTTP] :81 启动失败\n");
    return NULL;
  }
  httpd_uri_t u_status = { "/status", HTTP_GET, status_handler,        NULL };
  httpd_uri_t u_reset  = { "/reset",  HTTP_GET, reset_handler,         NULL };
  httpd_uri_t u_emo    = { "/emo",    HTTP_GET, emo_deprecated_handler, NULL };
  httpd_register_uri_handler(h, &u_status);
  httpd_register_uri_handler(h, &u_reset);
  httpd_register_uri_handler(h, &u_emo);
  printf("[HTTP] 控制通道已启动: :81（/status /reset；页面查询走这里，不被 /stream 阻塞）\n");
  return h;
}

// ============================================================================
// 15. Wi-Fi
// ============================================================================
static EventGroupHandle_t g_wifiEg = NULL;
#define WIFI_CONNECTED_BIT BIT0
static volatile bool g_wifiConnecting = false;

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg; (void)data;
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    if (g_wifiConnecting) esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    if (g_wifiEg) xEventGroupClearBits(g_wifiEg, WIFI_CONNECTED_BIT);
    if (g_wifiConnecting) esp_wifi_connect();
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    if (g_wifiEg) xEventGroupSetBits(g_wifiEg, WIFI_CONNECTED_BIT);
  }
}

static void start_ap_fallback() {
  g_wifiConnecting = false;
  esp_wifi_stop();
  wifi_config_t apc = {};
  strncpy((char *)apc.ap.ssid, AP_SSID, sizeof(apc.ap.ssid));
  apc.ap.ssid_len = (uint8_t)strlen(AP_SSID);
  strncpy((char *)apc.ap.password, AP_PASS, sizeof(apc.ap.password));
  apc.ap.channel = 1;
  apc.ap.max_connection = 2;
  apc.ap.authmode = WIFI_AUTH_WPA2_PSK;
  esp_wifi_set_mode(WIFI_MODE_AP);
  esp_wifi_set_config(WIFI_IF_AP, &apc);
  esp_wifi_start();
  vTaskDelay(pdMS_TO_TICKS(300));
  esp_netif_ip_info_t ip;
  esp_netif_t *apNetif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (apNetif && esp_netif_get_ip_info(apNetif, &ip) == ESP_OK) {
    printf("Wi-Fi 全部连接失败（含备用），已切换为热点模式: %s 密码 %s\n", AP_SSID, AP_PASS);
    printf("请连上该热点后访问: http://%s\n", ip4addr_ntoa((const ip4_addr_t *)&ip.ip));
  } else {
    printf("Wi-Fi 全部连接失败（含备用），已切换为热点模式: %s 密码 %s，地址 http://192.168.4.1\n", AP_SSID, AP_PASS);
  }
}

static bool wifi_begin() {
  esp_netif_init();
  esp_err_t err = esp_event_loop_create_default();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) { printf("[WIFI] event loop 失败\n"); return false; }
  esp_netif_create_default_wifi_sta();
  wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
  esp_wifi_init(&wc);

  g_wifiEg = xEventGroupCreate();
  esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
  esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);

  esp_wifi_set_mode(WIFI_MODE_STA);
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_start();

  // 依次尝试主 Wi-Fi、备用 Wi-Fi（每个 10 秒），全部失败才回落到热点模式
  const int nCand = (int)(sizeof(kWifiList) / sizeof(kWifiList[0]));
  for (int i = 0; i < nCand; i++) {
    const char *ssid = kWifiList[i].ssid;
    const char *pass = kWifiList[i].pass;
    if (!ssid || ssid[0] == '\0') continue;   // 未配置的备用项跳过

    g_wifiConnecting = false;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));

    wifi_config_t sta = {};
    size_t sLen = strlen(ssid);
    if (sLen > sizeof(sta.sta.ssid) - 1) sLen = sizeof(sta.sta.ssid) - 1;
    memcpy(sta.sta.ssid, ssid, sLen);
    size_t pLen = strlen(pass);
    if (pLen > sizeof(sta.sta.password) - 1) pLen = sizeof(sta.sta.password) - 1;
    memcpy(sta.sta.password, pass, pLen);
    sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    sta.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    esp_wifi_set_config(WIFI_IF_STA, &sta);

    xEventGroupClearBits(g_wifiEg, WIFI_CONNECTED_BIT);
    g_wifiConnecting = true;
    esp_wifi_connect();
    printf("正在连接 Wi-Fi(%d/%d): %s\n", i + 1, nCand, ssid);

    EventBits_t bits = xEventGroupWaitBits(g_wifiEg, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(10000));
    if (bits & WIFI_CONNECTED_BIT) {
      esp_netif_ip_info_t ip;
      esp_netif_t *staNetif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
      if (staNetif && esp_netif_get_ip_info(staNetif, &ip) == ESP_OK) {
        printf("Wi-Fi 已连接(%s)，请在浏览器打开: http://" IPSTR "（网关 " IPSTR "）\n", ssid,
               IP2STR(&ip.ip), IP2STR(&ip.gw));
        esp_netif_dns_info_t dns;
        memset(&dns, 0, sizeof(dns));
        if (esp_netif_get_dns_info(staNetif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK && dns.ip.type == ESP_IPADDR_TYPE_V4) {
          printf("[DNS] DHCP 下发的主 DNS: " IPSTR "\n", IP2STR(&dns.ip.u_addr.ip4));
        } else {
          printf("[DNS] DHCP 未提供 DNS\n");
        }
        // 指定可靠的公共 DNS（DHCP 下发 DNS 不可达时，NTP 域名解析会超时失败）
        esp_netif_dns_info_t d1, d2;
        memset(&d1, 0, sizeof(d1)); memset(&d2, 0, sizeof(d2));
        d1.ip.type = ESP_IPADDR_TYPE_V4;
        d2.ip.type = ESP_IPADDR_TYPE_V4;
        esp_netif_str_to_ip4("223.5.5.5", &d1.ip.u_addr.ip4);      // 阿里 DNS
        esp_netif_str_to_ip4("119.29.29.29", &d2.ip.u_addr.ip4);   // DNSPod
        esp_netif_set_dns_info(staNetif, ESP_NETIF_DNS_MAIN, &d1);
        esp_netif_set_dns_info(staNetif, ESP_NETIF_DNS_BACKUP, &d2);
        printf("[DNS] 已设置 DNS: 223.5.5.5 / 119.29.29.29\n");
      }
      return true;
    }
    printf("[WIFI] 连接 %s 超时，换下一个\n", ssid);
  }
  start_ap_fallback();
  return false;
}

// ---------- 轻量 NTP 客户端（BSD socket，带日志；比 lwIP SNTP 更易诊断） ----------
static bool ntp_query_host(const char *host, struct timeval *out) {
  // 纯 IP 直接构造地址，不走 DNS（避免 getaddrinfo 对数字串处理差异）
  struct sockaddr_in direct;
  memset(&direct, 0, sizeof(direct));
  direct.sin_family = AF_INET;
  direct.sin_port = htons(123);
  bool isIp = (inet_pton(AF_INET, host, &direct.sin_addr) == 1);

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_protocol = IPPROTO_UDP;
  struct addrinfo *res = NULL;
  struct sockaddr *sa = NULL;
  socklen_t salen = 0;
  if (isIp) {
    sa = (struct sockaddr *)&direct;
    salen = sizeof(direct);
  } else {
    int g = getaddrinfo(host, "123", &hints, &res);
    if (g != 0 || !res) {
      printf("[NTP] 解析失败 %s (err=%d)\n", host, g);
      return false;
    }
    sa = res->ai_addr;
    salen = res->ai_addrlen;
  }
  int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) { if (res) freeaddrinfo(res); return false; }
  struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  uint8_t pkt[48];
  memset(pkt, 0, sizeof(pkt));
  pkt[0] = 0x1B;   // LI=0 VN=3 Mode=3 (client)
  bool ok = false;
  if (sendto(fd, pkt, sizeof(pkt), 0, sa, salen) > 0) {
    uint8_t buf[48];
    int n = recv(fd, buf, sizeof(buf), 0);
    if (n >= 44) {
      uint32_t secs = ((uint32_t)buf[40] << 24) | ((uint32_t)buf[41] << 16) | ((uint32_t)buf[42] << 8) | buf[43];
      secs -= 2208988800UL;   // NTP 1900 -> Unix 1970
      if (secs > 1700000000UL) {
        out->tv_sec = (time_t)secs;
        out->tv_usec = 0;
        ok = true;
      }
    } else {
      printf("[NTP] 无应答 %s (n=%d)\n", host, n);
    }
  } else {
    printf("[NTP] 发送失败 %s\n", host);
  }
  close(fd);
  if (res) freeaddrinfo(res);
  return ok;
}

// ---------- 一次性网络诊断：TCP 出站 + UDP DNS ----------
static void tcp_probe(const char *ip, int port) {
  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0) { printf("[DIAG] TCP %s:%d socket失败\n", ip, port); return; }
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons((uint16_t)port);
  inet_pton(AF_INET, ip, &a.sin_addr);
  fcntl(fd, F_SETFL, O_NONBLOCK);
  int r = connect(fd, (struct sockaddr *)&a, sizeof(a));
  fd_set wf;
  FD_ZERO(&wf);
  FD_SET(fd, &wf);
  struct timeval t2 = { .tv_sec = 2, .tv_usec = 0 };
  int s = select(fd + 1, NULL, &wf, NULL, &t2);
  int soerr = 0;
  socklen_t sl = sizeof(soerr);
  getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
  printf("[DIAG] TCP %s:%d connect r=%d sel=%d err=%d\n", ip, port, r, s, soerr);
  close(fd);
}

static void net_diag(void) {
  // 默认路由 / 默认 netif 检查
  {
    esp_netif_ip_info_t ip;
    esp_netif_t *staNetif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (staNetif && esp_netif_get_ip_info(staNetif, &ip) == ESP_OK) {
      printf("[DIAG] STA ip=" IPSTR " mask=" IPSTR " gw=" IPSTR "\n",
             IP2STR(&ip.ip), IP2STR(&ip.netmask), IP2STR(&ip.gw));
    } else {
      printf("[DIAG] STA 无 IP 信息\n");
    }
    struct netif *dn = netif_default;
    if (dn) {
      char gws[16], ips[16];
      snprintf(gws, sizeof(gws), IPSTR, IP2STR(&dn->gw.u_addr.ip4));
      snprintf(ips, sizeof(ips), IPSTR, IP2STR(&dn->ip_addr.u_addr.ip4));
      printf("[DIAG] default netif ip=%s gw=%s up=%d\n", ips, gws, (int)netif_is_up(dn));
    } else {
      printf("[DIAG] default netif 为空（没有默认路由）\n");
    }
    esp_netif_dns_info_t dns;
    if (staNetif && esp_netif_get_dns_info(staNetif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK) {
      printf("[DIAG] DNS main=" IPSTR "\n", IP2STR(&dns.ip.u_addr.ip4));
    }
  }
  tcp_probe("192.168.1.1", 80);      // 网关
  tcp_probe("192.168.1.100", 9999);  // 本机 PC（无人监听时会收到 RST/被防火墙丢弃）
  tcp_probe("223.5.5.5", 80);        // 公网（阿里 DNS 的 80）
  // UDP DNS 查询 223.5.5.5:53 解析 ntp.aliyun.com
  int u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (u >= 0) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    inet_pton(AF_INET, "223.5.5.5", &a.sin_addr);
    uint8_t q[] = {
      0x12, 0x34, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x03, 'n', 't', 'p', 0x07, 'a', 'l', 'i', 'y', 'u', 'n', 0x03, 'c', 'o', 'm', 0x00,
      0x00, 0x01, 0x00, 0x01
    };
    int sn = sendto(u, q, sizeof(q), 0, (struct sockaddr *)&a, sizeof(a));
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t buf[128];
    int rn = recv(u, buf, sizeof(buf), 0);
    printf("[DIAG] UDP DNS 223.5.5.5:53 send=%d recv=%d errno=%d\n", sn, rn, errno);
    close(u);
  }
  // UDP NTP 直连 203.107.6.88:123（带 errno）
  int n = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (n >= 0) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(123);
    inet_pton(AF_INET, "203.107.6.88", &a.sin_addr);
    uint8_t pkt[48];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x1B;
    int sn = sendto(n, pkt, sizeof(pkt), 0, (struct sockaddr *)&a, sizeof(a));
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(n, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t buf[48];
    int rn = recv(n, buf, sizeof(buf), 0);
    printf("[DIAG] UDP NTP 203.107.6.88:123 send=%d recv=%d errno=%d\n", sn, rn, errno);
    close(n);
  }
}

static void ntp_task(void *arg) {
  (void)arg;
  static const char *hosts[] = {
    "ntp.aliyun.com", "ntp.tencent.com", "time.apple.com", "pool.ntp.org", "203.107.6.88"
  };
  vTaskDelay(pdMS_TO_TICKS(1500));
  net_diag();
  for (int round = 0; round < 30; round++) {
    for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++) {
      struct timeval tv;
      if (ntp_query_host(hosts[i], &tv)) {
        settimeofday(&tv, NULL);
        time_t t = tv.tv_sec;
        struct tm tmv;
        localtime_r(&t, &tmv);
        printf("[NTP] 时间同步成功(%s): %04d-%02d-%02d %02d:%02d:%02d CST\n", hosts[i],
               tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        vTaskDelete(NULL);
        return;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
  printf("[NTP] 时间同步失败：每日清零将依赖网页携带的日期(d=YYYYMMDD)\n");
  vTaskDelete(NULL);
}

// ============================================================================
// 16. app_main
// ============================================================================
extern "C" void app_main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  vTaskDelay(pdMS_TO_TICKS(300));

  printf("\n==== ESP32-S3 + OV5640 表情采样统计版（板端独立识别，每 10 秒 1 次）====\n");
  printf("firmware: %s\n", FW_VER);
  printf("free heap=%u  psram=%u\n",
         (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

  // NVS（统计 + Wi-Fi）
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    err = nvs_flash_init();
  }
  if (err != ESP_OK) printf("[NVS] 初始化失败: %s\n", esp_err_to_name(err));

  // 锁与缓冲
  g_camMux = xSemaphoreCreateMutex();
  g_snapMux = xSemaphoreCreateMutex();
  g_stateMux = xSemaphoreCreateMutex();
  g_snapBuf = (uint8_t *)heap_caps_malloc(SNAP_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  g_frameBuf = (uint8_t *)heap_caps_malloc((size_t)CAM_W * CAM_H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_snapBuf || !g_frameBuf) {
    printf("FAIL: PSRAM 工作缓冲分配失败（请确认 PSRAM 为 OPI 8MB）\n");
    return;
  }

  // 芯片温度
  if (tsens_begin()) {
    printf("[TSENS] 芯片温度传感器就绪: %.1f ℃（芯片内部温度，非环境温度）\n", (double)chip_temp_c());
  } else {
    printf("[TSENS] 芯片温度传感器初始化失败\n");
  }

  // 读取闪存统计
  stats_load();
  printf("[STATS] 闪存统计: 日期=%08lu 合计=%lu\n", (unsigned long)g_day, (unsigned long)g_total);

  // 摄像头
  if (camera_begin() != ESP_OK) {
    printf("FAIL: 摄像头初始化失败\n");
    return;
  }

  // 模型与解释器
  if (!tflm_init()) {
    printf("FAIL: TFLite Micro 初始化失败\n");
    return;
  }

  // 上电先自检推理一次？不做，交给采样任务（首轮串口会打印耗时）

  // Wi-Fi
  bool staOk = wifi_begin();
  setenv("TZ", "CST-8", 1);
  tzset();
  if (staOk) {
    xTaskCreate(ntp_task, "ntp", 4096, NULL, 3, NULL);
  }

  // HTTP 服务
  start_data_server();
  start_ctrl_server();

  // TF 卡：挂载并读取容量（未插卡不影响其它功能；放在网络就绪之后）
  sd_begin();
  // 外置模型：/sdcard/models/face.tflite、emotion.tflite 存在且校验通过则替换内置模型
  tflm_upgrade_from_sd();
  // 后台任务：建目录、清理过期采样图、把当前固件 bin 备份到卡里
  xTaskCreate(sd_bg_task, "sd_bg", 6144, NULL, 2, NULL);

  // OTA 状态
  if (esp_ota_get_next_update_partition(NULL) == NULL) {
    printf("[OTA] 当前分区表没有 OTA 槽位，网页固件更新不可用\n");
  } else {
    printf("[OTA] 网页固件更新已就绪：打开页面底部「固件更新」上传 .bin 即可\n");
  }

  printf("串口代号: 00=NONE 01=NEUTRAL 02=HAPPY 03=SAD 04=ANGRY 05=SURPRISED 06=FEAR 07=DISGUST\n");
  printf("输出格式: EMO:02,HAPPY,0.93（每 10 秒采样 1 次，每次打印一行）\n");

  // 采样任务（栈 24KB，放内部 RAM）
  BaseType_t ok = xTaskCreatePinnedToCore(sampler_task, "sampler", 24 * 1024, NULL, 5, NULL, 1);
  if (ok != pdPASS) {
    printf("FAIL: 采样任务创建失败\n");
    return;
  }
  printf("[SAM] 采样任务已启动，空闲堆=%u\n", (unsigned)esp_get_free_heap_size());
}
