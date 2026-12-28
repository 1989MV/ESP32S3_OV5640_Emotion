/*
 * ESP32-S3-WROOM-1-N16R8 + OV5640 表情识别模式（单文件版）
 *
 * 功能：
 *   1. 沿用已验证的摄像头 / Wi-Fi / MJPEG 实时视频与拍照下载
 *   2. 网页端用预训练模型 MediaPipe Face Landmarker（离线推理，无需训练）实时识别表情
 *   3. 识别到表情变化后，网页把代号回传给 ESP32，ESP32 从 USB 串口打印给电脑：
 *        EMO:02,HAPPY,0.93
 *      代号：00=NONE 无人脸 / 01=NEUTRAL 平静 / 02=HAPPY 高兴 / 03=SAD 难过
 *            04=ANGRY 生气 / 05=SURPRISED 惊讶 / 06=WINK 单眼眨眼
 *
 * 注意：表情识别模型运行在浏览器里（电脑首次打开页面需联网下载约 5MB 模型/引擎，
 *       之后走浏览器缓存），ESP32 负责视频流、页面托管、串口代号输出。
 *
 * Arduino IDE 工具菜单保持之前成功的设置：
 *   Board            : ESP32S3 Dev Module
 *   PSRAM            : OPI PSRAM
 *   Flash Size       : 16MB (128Mb)
 *   Flash Mode       : QIO 80MHz
 *   Partition Scheme : Huge APP (3MB No OTA/1MB SPIFFS)
 *   Port             : COM6
 */

#include <Arduino.h>
#include <WiFi.h>
#include "esp_camera.h"
#include "esp_http_server.h"

// ======== 1. Wi-Fi 配置（仅支持 2.4GHz）========
// 真实 Wi-Fi 账号密码放在同目录 secrets.h 中（已加入 .gitignore，不会上传 GitHub）：
//   #define WIFI_SSID     "你的 Wi-Fi 名称"
//   #define WIFI_PASSWORD "你的 Wi-Fi 密码"
// 也可以直接取消下面两行注释改这里；没有配置时用占位值，连不上会自动开热点。
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID     "your-wifi-ssid"
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD "your-wifi-password"
#endif
const char* ssid     = WIFI_SSID;
const char* password = WIFI_PASSWORD;

// 如果家里/办公室没有 2.4G Wi-Fi，连接失败会自动开启此热点：
const char* ap_ssid  = "ESP32-OV5640";
const char* ap_pass  = "12345678";
// ====================================================

// 你已验证成功的 ESP32-S3-WROOM-1-N16R8 CAM 引脚
#define PWDN  -1
#define RESET -1
#define XCLK  15
#define SIOD   4
#define SIOC   5
#define VSYNC  6
#define HREF   7
#define PCLK  13
#define D0    11
#define D1     9
#define D2     8
#define D3    10
#define D4    12
#define D5    18
#define D6    17
#define D7    16

static camera_config_t cfg = {};
static httpd_handle_t stream_httpd = NULL;   // 数据通道 :80  页面 / 拍照 / MJPEG 视频流
static httpd_handle_t ctrl_httpd   = NULL;   // 控制通道 :81  /emo 代号回传 + /status，独立于视频流，不抢连接

// ================= 表情代号（与网页端保持一致） =================
// 00=NONE 无人脸 | 01=NEUTRAL 平静 | 02=HAPPY 高兴 | 03=SAD 难过
// 04=ANGRY 生气 | 05=SURPRISED 惊讶 | 06=WINK 单眼眨眼
enum EmoCode {
  EMO_NONE = 0, EMO_NEUTRAL = 1, EMO_HAPPY = 2, EMO_SAD = 3,
  EMO_ANGRY = 4, EMO_SURPRISED = 5, EMO_WINK = 6, EMO_MAX = 6
};
static const char* const EMO_NAMES[] = {
  "NONE", "NEUTRAL", "HAPPY", "SAD", "ANGRY", "SURPRISED", "WINK"
};

static volatile int      g_lastCode   = -1;   // 上一次输出到串口的代号（-1 = 尚未输出）
static volatile float    g_lastScore  = 0.0f; // 最近一次置信度
static volatile uint32_t g_emoEvents  = 0;    // 表情切换次数

static const char* emoName(int code) {
  return (code >= 0 && code <= EMO_MAX) ? EMO_NAMES[code] : "UNKNOWN";
}

// 串口输出一行：EMO:02,HAPPY,0.93（同代号不重复刷屏）
static void emitEmo(int code, float score) {
  if (code < 0 || code > EMO_MAX) return;
  if (score < 0) score = 0;
  if (score > 1) score = 1;
  if (code == g_lastCode) { g_lastScore = score; return; }
  g_lastCode  = code;
  g_lastScore = score;
  g_emoEvents++;
  Serial.printf("EMO:%02d,%s,%.2f\n", code, emoName(code), score);
}

// ============================ 网页 ============================
static const char* INDEX_HTML = R"rawliteral(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-S3 表情识别 · OV5640</title>
<style>
  :root{
    --bg:#080c17; --card:rgba(255,255,255,.045); --line:rgba(255,255,255,.09);
    --txt:#eef2fb; --dim:#8b97ad; --accent:#34e0b0; --accent2:#6c8cff; --warn:#ffb020; --bad:#ff5d6c;
    --mono:"Cascadia Code","JetBrains Mono",Consolas,"Courier New",monospace;
  }
  *{box-sizing:border-box}
  html,body{margin:0;padding:0}
  body{
    min-height:100vh; color:var(--txt);
    font-family:"Segoe UI","Microsoft YaHei",system-ui,-apple-system,sans-serif;
    background:
      radial-gradient(900px 500px at 12% -8%, rgba(108,140,255,.20), transparent 60%),
      radial-gradient(800px 520px at 105% 0%, rgba(52,224,176,.13), transparent 60%),
      var(--bg);
  }
  .top{display:flex;align-items:center;justify-content:space-between;gap:16px;flex-wrap:wrap;
       padding:18px 26px 10px;max-width:1280px;margin:0 auto}
  .brand{display:flex;align-items:center;gap:14px}
  .logo{width:42px;height:42px;border-radius:12px;display:grid;place-items:center;font-size:20px;
        background:linear-gradient(135deg,var(--accent2),var(--accent));color:#07101c;font-weight:900;
        box-shadow:0 6px 22px rgba(52,224,176,.28)}
  h1{font-size:19px;margin:0;letter-spacing:.3px}
  .brand p{margin:3px 0 0;font-size:12px;color:var(--dim)}
  .pills{display:flex;gap:8px;flex-wrap:wrap}
  .pill{display:inline-flex;align-items:center;gap:7px;padding:6px 12px;border-radius:999px;
        background:var(--card);border:1px solid var(--line);font-size:12.5px;color:var(--dim)}
  .pill i{width:8px;height:8px;border-radius:50%;background:#6b7488;display:inline-block;flex:none}
  .pill.ok{color:#b9f5e3;border-color:rgba(52,224,176,.35);background:rgba(52,224,176,.08)}
  .pill.ok i{background:var(--accent);box-shadow:0 0 8px var(--accent)}
  .pill.loading{color:#ffe1ae;border-color:rgba(255,176,32,.35);background:rgba(255,176,32,.08)}
  .pill.loading i{background:var(--warn);animation:pulse 1s infinite}
  .pill.err{color:#ffc2c8;border-color:rgba(255,93,108,.4);background:rgba(255,93,108,.1)}
  .pill.err i{background:var(--bad)}
  @keyframes pulse{50%{opacity:.25}}
  main{max-width:1280px;margin:0 auto;padding:10px 26px 34px;display:grid;
       grid-template-columns:minmax(0,1.45fr) minmax(320px,1fr);gap:20px;align-items:start}
  @media (max-width:940px){ main{grid-template-columns:1fr} }
  .stage{min-width:0}
  .video-wrap{position:relative;width:100%;aspect-ratio:4/3;border-radius:18px;overflow:hidden;
              background:#03050b;border:1px solid var(--line);
              box-shadow:0 24px 60px rgba(0,0,0,.45), inset 0 0 0 1px rgba(255,255,255,.02)}
  #vid{width:100%;height:100%;object-fit:contain;display:block;background:#03050b}
  #overlay{position:absolute;inset:0;width:100%;height:100%;pointer-events:none}
  .chip{position:absolute;display:inline-flex;align-items:center;gap:6px;padding:5px 11px;border-radius:999px;
        font-size:12px;font-weight:600;letter-spacing:.8px;background:rgba(5,9,18,.72);
        border:1px solid rgba(255,255,255,.14);backdrop-filter:blur(6px)}
  .live{top:12px;left:12px;color:#b9f5e3}
  .live i{width:7px;height:7px;border-radius:50%;background:var(--accent);box-shadow:0 0 8px var(--accent);animation:pulse 1.4s infinite}
  .live.paused{color:#c3cad8}.live.paused i{background:#7c8799;box-shadow:none;animation:none}
  .vcode{top:12px;right:12px;color:#07101c;background:var(--accent);border-color:transparent;font-family:var(--mono);letter-spacing:1px}
  .facehint{bottom:14px;left:50%;transform:translateX(-50%);color:#ffe1ae;border-color:rgba(255,176,32,.35);
            transition:opacity .25s;opacity:0;pointer-events:none}
  .facehint.show{opacity:1}
  .stage-hint{position:absolute;inset:0;display:flex;flex-direction:column;align-items:center;justify-content:center;
              gap:10px;text-align:center;padding:24px;background:rgba(5,8,16,.72);backdrop-filter:blur(4px);
              transition:opacity .3s}
  .stage-hint.hide{opacity:0;pointer-events:none}
  .stage-hint h4{margin:0;font-size:17px}
  .stage-hint p{margin:0;font-size:12.5px;color:var(--dim);max-width:420px;line-height:1.6}
  .spinner{width:34px;height:34px;border-radius:50%;border:3px solid rgba(255,255,255,.14);
           border-top-color:var(--accent);animation:spin .8s linear infinite}
  @keyframes spin{to{transform:rotate(360deg)}}
  .controls{display:flex;gap:10px;flex-wrap:wrap;margin-top:14px}
  .btn{appearance:none;border:1px solid var(--line);background:rgba(255,255,255,.05);color:var(--txt);
       padding:10px 18px;border-radius:10px;font-size:14px;text-decoration:none;cursor:pointer;
       transition:transform .12s, background .2s, border-color .2s;font-family:inherit}
  .btn:hover{background:rgba(255,255,255,.09);border-color:rgba(255,255,255,.18)}
  .btn:active{transform:scale(.97)}
  .btn.primary{background:linear-gradient(135deg,#3ee9bb,#3bb4ff);color:#05121d;border:none;font-weight:700;
               box-shadow:0 8px 24px rgba(52,224,176,.25)}
  .btn.primary.paused{background:linear-gradient(135deg,#ffb020,#ff7a59);box-shadow:0 8px 24px rgba(255,150,50,.22)}
  .panel{display:flex;flex-direction:column;gap:14px;min-width:0}
  .card{background:var(--card);border:1px solid var(--line);border-radius:16px;padding:16px 18px}
  .card h3{margin:0 0 12px;font-size:13px;font-weight:600;color:var(--dim);letter-spacing:.6px;
           display:flex;justify-content:space-between;align-items:center;gap:10px}
  .card h3 .fmt{font-family:var(--mono);font-size:11.5px;color:#7ee8cf;background:rgba(52,224,176,.08);
                border:1px solid rgba(52,224,176,.22);padding:2px 8px;border-radius:6px;letter-spacing:0}
  .result{display:flex;align-items:center;gap:16px;position:relative;overflow:hidden;
          background:linear-gradient(135deg, rgba(255,255,255,.055), rgba(255,255,255,.02));padding:20px 20px 18px}
  .result::before{content:"";position:absolute;left:0;top:0;bottom:0;width:4px;background:var(--c,#9fb0c8);
                  box-shadow:0 0 26px var(--c,#9fb0c8)}
  .emoji{width:76px;height:76px;flex:none;border-radius:20px;display:grid;place-items:center;font-size:44px;
         background:rgba(255,255,255,.06);border:1px solid var(--line)}
  .result.pop .emoji{animation:pop .38s ease}
  @keyframes pop{0%{transform:scale(.82)}60%{transform:scale(1.08)}100%{transform:scale(1)}}
  .rmeta{min-width:0;flex:1}
  .len{font-family:var(--mono);font-size:23px;font-weight:700;letter-spacing:1px;color:var(--c,#eef2fb);line-height:1.15}
  .lzh{font-size:14px;color:#cfd6e4;margin-top:2px}
  .codeline{font-size:12.5px;color:var(--dim);margin-top:6px}
  .codeline b{font-family:var(--mono);font-size:19px;color:#07101c;background:var(--c,#9fb0c8);
              border-radius:7px;padding:1px 9px;margin-left:4px;display:inline-block;vertical-align:middle}
  .conf{display:flex;align-items:center;gap:9px;margin-top:10px}
  .conf-bar{flex:1;height:6px;border-radius:4px;background:rgba(255,255,255,.09);overflow:hidden}
  .conf-bar span{display:block;height:100%;width:0%;border-radius:4px;background:var(--c,#9fb0c8);
                 transition:width .25s ease, background .25s}
  .conf-txt{font-family:var(--mono);font-size:12.5px;color:#cfd6e4;min-width:40px;text-align:right}
  .bars{display:flex;flex-direction:column;gap:8px}
  .bar{display:grid;grid-template-columns:124px 1fr 38px;align-items:center;gap:10px;font-size:12.5px}
  .bar .nm{color:#cdd5e3;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
  .bar .nm small{color:var(--dim);margin-left:5px;font-size:11px}
  .bar .track{height:7px;border-radius:4px;background:rgba(255,255,255,.07);overflow:hidden}
  .bar .fill{display:block;height:100%;width:0%;border-radius:4px;background:var(--bc,#9fb0c8);
             transition:width .22s ease}
  .bar .val{font-family:var(--mono);color:var(--dim);text-align:right}
  .bar.top .nm{color:#fff;font-weight:600}
  .bar.top .val{color:#fff}
  .log{list-style:none;margin:0;padding:0;display:flex;flex-direction:column;gap:6px;max-height:196px;overflow:auto}
  .log li{display:flex;align-items:center;gap:9px;font-size:12.5px;padding:6px 9px;border-radius:9px;
          background:rgba(255,255,255,.035);border:1px solid rgba(255,255,255,.05);
          animation:slidein .28s ease}
  @keyframes slidein{from{opacity:0;transform:translateY(-5px)}to{opacity:1;transform:none}}
  .log time{font-family:var(--mono);color:var(--dim);font-size:11.5px;flex:none}
  .log .cd{font-family:var(--mono);font-weight:700;padding:1px 7px;border-radius:6px;color:#07101c;
           background:var(--lc,#9fb0c8);flex:none}
  .log .lb{color:#e6ebf5;flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
  .log .sc{font-family:var(--mono);color:var(--dim);font-size:11.5px;flex:none}
  .log .empty{color:var(--dim);justify-content:center;background:none;border-style:dashed}
  .foot{max-width:1280px;margin:0 auto;padding:0 26px 26px;color:var(--dim);font-size:12px;line-height:1.7}
  .foot code{font-family:var(--mono);color:#8fe9d2;background:rgba(52,224,176,.07);padding:1px 6px;border-radius:5px}
</style>
</head>
<body>
<header class="top">
  <div class="brand">
    <div class="logo">◉</div>
    <div>
      <h1>ESP32-S3 表情识别</h1>
      <p>OV5640 实时画面 · MediaPipe Face Landmarker · 识别结果经串口输出代号</p>
    </div>
  </div>
  <div class="pills">
    <span class="pill loading" id="pillCam"><i></i><span>摄像头连接中</span></span>
    <span class="pill loading" id="pillModel"><i></i><span>识别模型加载中</span></span>
    <span class="pill" id="pillSerial"><i></i><span>串口通道检测中</span></span>
  </div>
</header>

<main>
  <section class="stage">
    <div class="video-wrap">
      <img id="vid" alt="ESP32-S3 OV5640 实时画面">
      <canvas id="overlay"></canvas>
      <span class="chip live" id="liveChip"><i></i><span id="liveTxt">LIVE</span></span>
      <span class="chip vcode" id="vcode">CODE 00</span>
      <span class="chip facehint" id="faceHint">请将脸正对镜头</span>
      <div class="stage-hint" id="stageHint">
        <div class="spinner" id="hintSpin"></div>
        <h4 id="hintTitle">正在加载表情识别模型…</h4>
        <p id="hintSub">首次打开需联网下载约 5 MB 的识别引擎与模型文件，之后会使用浏览器缓存，几秒即可就绪。</p>
        <button class="btn" id="hintBtn" style="display:none">重试加载</button>
      </div>
    </div>
    <div class="controls">
      <button class="btn primary" id="btnRun">暂停识别</button>
      <button class="btn" id="btnShot">抓拍当前画面</button>
      <button class="btn" id="btnDown">下载 JPG</button>
    </div>
  </section>

  <section class="panel">
    <div class="card result" id="resultCard" style="--c:#5b6478">
      <div class="emoji" id="emoji">👤</div>
      <div class="rmeta">
        <div class="len" id="labelEn">NONE</div>
        <div class="lzh" id="labelZh">未检测到人脸</div>
        <div class="codeline">表情代号<b id="codeBig">00</b></div>
        <div class="conf">
          <div class="conf-bar"><span id="confFill"></span></div>
          <span class="conf-txt" id="confTxt">0%</span>
        </div>
      </div>
    </div>

    <div class="card">
      <h3>表情匹配度 <span style="font-weight:400;letter-spacing:0">（平滑后的实时分值）</span></h3>
      <div class="bars" id="bars"></div>
    </div>

    <div class="card">
      <h3>串口输出记录 <span class="fmt" id="fmtBadge">EMO:00,NONE,0.00</span></h3>
      <ul class="log" id="log"><li class="empty">等待识别结果…</li></ul>
    </div>
  </section>
</main>

<div class="foot">
  串口参数 <code>115200 8N1</code>，每识别到一种新表情输出一行 <code>EMO:代号,名称,置信度</code>（如 <code>EMO:02,HAPPY,0.93</code>，无人脸为 <code>EMO:00,NONE,0.00</code>）。
  代号：<code>00</code> 无人脸 · <code>01</code> 平静 · <code>02</code> 高兴 · <code>03</code> 难过 · <code>04</code> 生气 · <code>05</code> 惊讶 · <code>06</code> 眨眼。
  请保持页面打开：模型在本页面（浏览器）中运行，识别到变化后把代号回传给 ESP32，由 ESP32 从 USB 串口打印给电脑。
</div>

<script>
(function(){
  "use strict";
  var $ = function(id){ return document.getElementById(id); };
  var clamp = function(v,a,b){ a = (a===undefined)?0:a; b = (b===undefined)?1:b; return Math.min(b, Math.max(a, v)); };

  // ---------- 表情定义（代号与固件侧一致） ----------
  var LABELS = {
    NONE:     { code:0, en:'NONE',      zh:'未检测到人脸', emoji:'👤', color:'#5b6478' },
    NEUTRAL:  { code:1, en:'NEUTRAL',   zh:'平静',         emoji:'😐', color:'#9fb0c8' },
    HAPPY:    { code:2, en:'HAPPY',     zh:'高兴 / 微笑',  emoji:'😄', color:'#ffb020' },
    SAD:      { code:3, en:'SAD',       zh:'难过',         emoji:'😢', color:'#5b9dff' },
    ANGRY:    { code:4, en:'ANGRY',     zh:'生气',         emoji:'😠', color:'#ff5d5d' },
    SURPRISED:{ code:5, en:'SURPRISED', zh:'惊讶',         emoji:'😲', color:'#c58bff' },
    WINK:     { code:6, en:'WINK',      zh:'单眼眨眼',     emoji:'😉', color:'#2ee6c5' }
  };
  var BAR_DEFS = [
    ['HAPPY','高兴'], ['SURPRISED','惊讶'], ['ANGRY','生气'],
    ['SAD','难过'], ['WINK','眨眼'], ['NEUTRAL','平静']
  ];

  // ---------- 资源地址（多镜像回退） ----------
  var TASKS = '@mediapipe/tasks-vision@0.10.18';
  var LIB_BASES = [
    'https://fastly.jsdelivr.net/npm/',
    'https://gcore.jsdelivr.net/npm/',
    'https://unpkg.com/'
  ];
  var MODEL_URLS = [
    'https://fastly.jsdelivr.net/gh/joshuaknipe/hands-down@main/models/face_landmarker.task',
    'https://fastly.jsdelivr.net/gh/chan4kum/opencv-eye-blink-detection@main/models/face_landmarker.task',
    'https://gcore.jsdelivr.net/gh/joshuaknipe/hands-down@main/models/face_landmarker.task',
    'https://storage.googleapis.com/mediapipe-models/face_landmarker/face_landmarker/float16/1/face_landmarker.task'
  ];

  // ---------- DOM ----------
  var vid = $('vid'), overlay = $('overlay'), octx = overlay.getContext('2d');
  var work = document.createElement('canvas'); work.width = 480; work.height = 360;
  var wctx = work.getContext('2d', { willReadFrequently:false });
  var CTRL = location.protocol + '//' + location.hostname + ':81';   // 控制通道（第二 HTTP 服务，独立于视频流）

  // ---------- 状态 ----------
  var lm = null;                 // FaceLandmarker
  var running = true;            // 是否识别中
  var camReady = false;
  var loading = false;
  var smoothing = null;          // EMA 平滑后的表情分值
  var current = { label:'NONE', val:0 };
  var pending = { label:'NONE', since:0 };
  var noFaceSince = 0, holdUntil = 0, lastCommit = 0, lastFaceSeen = 0;
  var lastAcked = -1, lastLoggedCode = -1, lastDetectTs = 0, busy = false;
  var faceVisible = false;

  // ---------- 状态胶囊 ----------
  function pill(id, state, text){
    var el = $(id);
    el.className = 'pill' + (state ? ' ' + state : '');
    el.lastElementChild.textContent = text;
  }

  // ---------- 结果卡片 / 柱状条 ----------
  var barEls = {};
  (function buildBars(){
    var wrap = $('bars');
    BAR_DEFS.forEach(function(d){
      var row = document.createElement('div'); row.className = 'bar';
      row.innerHTML = '<span class="nm">' + d[1] + '<small>' + d[0] + '</small></span>' +
                      '<span class="track"><i class="fill" style="--bc:' + LABELS[d[0]].color + '"></i></span>' +
                      '<span class="val">0%</span>';
      wrap.appendChild(row);
      barEls[d[0]] = { row: row, fill: row.querySelector('.fill'), val: row.querySelector('.val') };
    });
  })();

  function renderResult(){
    var L = LABELS[current.label];
    $('resultCard').style.setProperty('--c', L.color);
    $('emoji').textContent = L.emoji;
    $('labelEn').textContent = L.en;
    $('labelZh').textContent = L.zh;
    $('codeBig').textContent = ('0' + L.code).slice(-2);
    var pct = Math.round(clamp(current.val) * 100);
    $('confFill').style.width = pct + '%';
    $('confTxt').textContent = pct + '%';
    $('vcode').textContent = 'CODE ' + ('0' + L.code).slice(-2);
    var card = $('resultCard');
    card.classList.remove('pop'); void card.offsetWidth; card.classList.add('pop');
  }

  function updateConfUI(val){
    var pct = Math.round(clamp(val) * 100);
    $('confFill').style.width = pct + '%';
    $('confTxt').textContent = pct + '%';
  }

  function renderBars(all){
    if (!all) { all = {}; }
    var keys = BAR_DEFS.map(function(d){ return d[0]; });
    var sum = 0;
    keys.forEach(function(k){ sum += Math.max(0, all[k] || 0); });
    var topKey = null, topVal = -1;
    if (faceVisible && sum > 0.02){
      keys.forEach(function(k){ if ((all[k] || 0) > topVal){ topVal = all[k] || 0; topKey = k; } });
    }
    keys.forEach(function(k){
      var v = Math.max(0, all[k] || 0);
      var pct = sum > 0.02 ? Math.round(v / sum * 100) : 0;
      var b = barEls[k];
      b.fill.style.width = pct + '%';
      b.val.textContent = pct + '%';
      b.row.classList.toggle('top', k === topKey);
    });
  }

  // ---------- 表情判定（把模型输出的面部动作系数映射为表情） ----------
  function toMap(blendshapes){
    var m = {};
    if (!blendshapes) return m;
    for (var i = 0; i < blendshapes.length; i++){ var c = blendshapes[i]; m[c.categoryName] = c.score; }
    return m;
  }

  function rawScores(bs){
    var g = function(k){ return bs[k] || 0; };
    var avg = function(a, b){ return (g(a) + g(b)) / 2; };
    var smile   = avg('mouthSmileLeft', 'mouthSmileRight');
    var smileLo = avg('mouthLowerDownLeft', 'mouthLowerDownRight');
    var frown   = avg('mouthFrownLeft', 'mouthFrownRight');
    var browDn  = avg('browDownLeft', 'browDownRight');
    var browIn  = g('browInnerUp');
    var browOut = avg('browOuterUpLeft', 'browOuterUpRight');
    var jawOpen = g('jawOpen');
    var eyeWide = avg('eyeWideLeft', 'eyeWideRight');
    var eyeSq   = avg('eyeSquintLeft', 'eyeSquintRight');
    var shrug   = g('mouthShrugUpper');
    var sneer   = avg('noseSneerLeft', 'noseSneerRight');
    var bl = g('eyeBlinkLeft'), br = g('eyeBlinkRight');
    var winkHi = Math.max(bl, br), winkLo = Math.min(bl, br);
    var wink = clamp((winkHi - 0.55) / 0.25) * clamp((0.35 - winkLo) / 0.25) * clamp((winkHi - winkLo - 0.30) / 0.20);

    var happy = 0.55 * clamp((smile - 0.35) / 0.45) + 0.30 * clamp((smileLo - 0.12) / 0.35) + 0.15 * clamp((eyeSq - 0.30) / 0.35);
    var surprised = 0.35 * clamp(browIn / 0.55) + 0.20 * clamp(browOut / 0.35) + 0.25 * clamp(jawOpen / 0.35) + 0.20 * clamp(eyeWide / 0.30);
    var angry = (0.50 * clamp(browDn / 0.50) + 0.20 * clamp((eyeSq - 0.40) / 0.30) + 0.15 * clamp(sneer / 0.30) + 0.15 * clamp(jawOpen / 0.30))
              * clamp(1 - 0.45 * clamp((smile - 0.55) / 0.30)) * clamp(1 - 0.80 * clamp(frown / 0.10));
    var sad = (0.42 * clamp(frown / 0.12) + 0.24 * clamp(shrug / 0.12) + 0.20 * clamp(browDn / 0.45) + 0.14 * clamp((browIn - 0.15) / 0.35))
            * clamp(1 - 0.90 * clamp((smile - 0.15) / 0.30)) * clamp(1 - 1.50 * clamp((jawOpen - 0.20) / 0.30));
    return { HAPPY: clamp(happy), SAD: clamp(sad), ANGRY: clamp(angry), SURPRISED: clamp(surprised), WINK: clamp(wink) };
  }

  function decide(s){
    var bestLabel = 'NEUTRAL', best = 0;
    ['HAPPY','SAD','ANGRY','SURPRISED'].forEach(function(k){
      if (s[k] > best){ best = s[k]; bestLabel = k; }
    });
    var neutral = clamp(1 - best / 0.45);
    var all = { HAPPY:s.HAPPY, SAD:s.SAD, ANGRY:s.ANGRY, SURPRISED:s.SURPRISED, WINK:s.WINK, NEUTRAL:neutral };
    if (s.WINK > 0.60) return { label:'WINK', val:s.WINK, all:all };
    if (best < 0.32)   return { label:'NEUTRAL', val:neutral, all:all };
    return { label:bestLabel, val:best, all:all };
  }

  // ---------- 串口日志 / 回传 ESP32 ----------
  function pad2(n){ return ('0' + n).slice(-2); }
  function nowStr(){
    var d = new Date();
    return pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
  }
  function addLog(label, val){
    var L = LABELS[label], log = $('log');
    var empty = log.querySelector('.empty'); if (empty) empty.remove();
    var li = document.createElement('li');
    li.style.setProperty('--lc', L.color);
    li.innerHTML = '<time>' + nowStr() + '</time><span class="cd">' + pad2(L.code) + '</span>' +
                   '<span class="lb">' + L.en + ' · ' + L.zh + '</span><span class="sc">' + val.toFixed(2) + '</span>';
    log.insertBefore(li, log.firstChild);
    while (log.children.length > 8) log.removeChild(log.lastChild);
    $('fmtBadge').textContent = 'EMO:' + pad2(L.code) + ',' + L.en + ',' + val.toFixed(2);
  }

  function sendCode(c){
    var L = LABELS[c.label], code = L.code;
    var url = CTRL + '/emo?code=' + code + '&s=' + c.val.toFixed(3);
    fetch(url, { cache:'no-store' }).then(function(r){
      if (!r.ok) throw new Error('http ' + r.status);
      return r.json();
    }).then(function(){
      lastAcked = code;
      pill('pillSerial', 'ok', '串口通道 已连接');
      if (code !== lastLoggedCode){
        lastLoggedCode = code;
        addLog(c.label, c.val);
      }
    }).catch(function(){
      pill('pillSerial', 'err', '串口通道 未连接');
    });
  }

  function commit(label, val, now){
    current = { label:label, val: clamp(val) };
    pending = { label:label, since: now };
    lastCommit = now;
    holdUntil = (label === 'WINK') ? now + 900 : 0;
    renderResult();
    sendCode(current);
  }

  function consider(target, now){
    if (target.label !== pending.label) pending = { label: target.label, since: now };
    if (target.label === current.label) return;
    if (now < holdUntil) return;
    if (target.label === 'NONE' && current.label === 'NONE') return;
    var hold = target.label === 'WINK' ? 200 : (target.label === 'NONE' ? 0 : 420);
    if (now - pending.since >= hold && now - lastCommit >= 200) commit(target.label, target.val, now);
  }

  // ---------- 视频叠加层：人脸框角标 ----------
  function resizeOverlay(){
    var r = overlay.getBoundingClientRect(), dpr = window.devicePixelRatio || 1;
    overlay.width = Math.max(2, Math.round(r.width * dpr));
    overlay.height = Math.max(2, Math.round(r.height * dpr));
  }
  window.addEventListener('resize', resizeOverlay);

  function clearOverlay(){ octx.clearRect(0, 0, overlay.width, overlay.height); }

  function drawFaceBox(lmks){
    clearOverlay();
    if (!lmks || !lmks.length) return;
    var W = overlay.width, H = overlay.height;
    var minx = 1, maxx = 0, miny = 1, maxy = 0;
    for (var i = 0; i < lmks.length; i++){
      var p = lmks[i];
      if (p.x < minx) minx = p.x; if (p.x > maxx) maxx = p.x;
      if (p.y < miny) miny = p.y; if (p.y > maxy) maxy = p.y;
    }
    var pad = 0.035;
    var x0 = clamp(minx - pad) * W, y0 = clamp(miny - pad) * H;
    var x1 = clamp(maxx + pad) * W, y1 = clamp(maxy + pad) * H;
    var L = Math.min(x1 - x0, y1 - y0) * 0.24; if (L < 10) L = 10;
    var col = LABELS[current.label].color;
    octx.save();
    octx.strokeStyle = col; octx.lineWidth = Math.max(2, W / 400); octx.lineCap = 'round'; octx.lineJoin = 'round';
    octx.shadowColor = col; octx.shadowBlur = 12;
    var corners = [[x0,y0,1,1],[x1,y0,-1,1],[x1,y1,-1,-1],[x0,y1,1,-1]];
    for (var c = 0; c < 4; c++){
      var cx = corners[c][0], cy = corners[c][1], sx = corners[c][2], sy = corners[c][3];
      octx.beginPath(); octx.moveTo(cx + sx * L, cy); octx.lineTo(cx, cy); octx.lineTo(cx, cy + sy * L); octx.stroke();
    }
    octx.restore();
  }

  // ---------- 识别主循环 ----------
  var lastNoFaceUi = 0;
  function tick(){
    if (!running || !lm || !camReady || busy) return;
    var now = performance.now();
    if (now - lastDetectTs < 75) return;   // 约 10~12 fps，足够表情判定且不卡页面
    if (vid.naturalWidth === 0) return;
    busy = true;
    try {
      wctx.drawImage(vid, 0, 0, work.width, work.height);
      var ts = Math.floor(now); if (ts <= lastDetectTs) ts = lastDetectTs + 1;
      lastDetectTs = ts;
      var res = lm.detectForVideo(work, ts);
      handleResult(res, now);
    } catch (e) {
      // 单帧异常忽略，避免循环中断
    }
    busy = false;
  }

  function handleResult(res, now){
    var faces = res && res.faceLandmarks ? res.faceLandmarks : [];
    var face = faces.length > 0;
    faceVisible = face;

    if (face){
      noFaceSince = 0; lastFaceSeen = now;
      var bs = toMap(res.faceBlendshapes && res.faceBlendshapes[0] ? res.faceBlendshapes[0].categories : null);
      var raw = rawScores(bs);
      if (!smoothing) { smoothing = Object.assign({}, raw); }
      else {
        var A = 0.45;
        ['HAPPY','SAD','ANGRY','SURPRISED','WINK'].forEach(function(k){
          smoothing[k] = smoothing[k] * (1 - A) + raw[k] * A;
        });
      }
      var dec = decide(smoothing);
      renderBars(dec.all);
      drawFaceBox(faces[0]);
      $('faceHint').classList.remove('show');
      consider(dec, now);
      if (dec.label === current.label){ current.val = dec.val; updateConfUI(dec.val); }
    } else {
      if (noFaceSince === 0) noFaceSince = now;
      if (noFaceSince > 0 && now - noFaceSince > 350) $('faceHint').classList.add('show');
      if (now - lastNoFaceUi > 150){
        lastNoFaceUi = now;
        renderBars(null);
      }
      clearOverlay();
      if (now - noFaceSince >= 900) consider({ label:'NONE', val:0 }, now);
    }
  }

  // ---------- 模型加载 ----------
  function setHint(mode, title, sub){
    var hint = $('stageHint');
    hint.classList.remove('hide');
    $('hintTitle').textContent = title;
    $('hintSub').textContent = sub || '';
    $('hintSpin').style.display = (mode === 'loading') ? 'block' : 'none';
    $('hintBtn').style.display = (mode === 'error') ? 'inline-block' : 'none';
  }
  function hideHint(){ $('stageHint').classList.add('hide'); }

  function importVision(){
    var i = 0;
    function next(){
      if (i >= LIB_BASES.length) return Promise.reject(new Error('无法从 CDN 加载识别引擎'));
      var url = LIB_BASES[i++] + TASKS + '/vision_bundle.mjs';
      return import(url).then(function(mod){
        var v = mod.default || mod;
        if (!v || !v.FaceLandmarker) throw new Error('engine invalid');
        return { vision:v, base:url.slice(0, url.length - 'vision_bundle.mjs'.length) };
      }).catch(function(){ return next(); });
    }
    return next();
  }

  function createLandmarker(vision, fileset){
    var i = 0;
    function next(){
      if (i >= MODEL_URLS.length) return Promise.reject(new Error('识别模型文件下载失败'));
      var url = MODEL_URLS[i++];
      var opts = function(del){ return {
        baseOptions: { modelAssetPath:url, delegate:del },
        runningMode: 'VIDEO', numFaces: 1,
        outputFaceBlendshapes: true, outputFaceLandmarks: true
      }; };
      return vision.FaceLandmarker.createFromOptions(fileset, opts('GPU'))
        .catch(function(){ return vision.FaceLandmarker.createFromOptions(fileset, opts('CPU')); })
        .catch(function(){ return next(); });
    }
    return next();
  }

  function loadModel(){
    if (loading || lm) return;
    loading = true;
    pill('pillModel', 'loading', '识别模型加载中');
    if (running) setHint('loading', '正在加载表情识别模型…', '首次打开需联网下载约 5 MB 的识别引擎与模型文件，之后会使用浏览器缓存，几秒即可就绪。');
    importVision().then(function(o){
      return o.vision.FilesetResolver.forVisionTasks(o.base + 'wasm').then(function(fileset){
        return createLandmarker(o.vision, fileset);
      });
    }).then(function(landmarker){
      lm = landmarker; loading = false;
      pill('pillModel', 'ok', '识别模型就绪');
      if (running) hideHint();
      resizeOverlay();
    }).catch(function(err){
      loading = false;
      pill('pillModel', 'err', '识别模型加载失败');
      setHint('error', '识别模型加载失败', '请确认电脑可以访问互联网（CDN），然后点重试。错误：' + (err && err.message ? err.message : err));
    });
  }
  $('hintBtn').addEventListener('click', function(){ loadModel(); });

  // ---------- 实时视频（MJPEG）+ 连通性看护 ----------
  var lastCamOk = 0, lastCamProbe = 0;
  function setCamOnline(ok){
    if (ok === camReady) return;
    camReady = ok;
    pill('pillCam', ok ? 'ok' : 'err', ok ? '摄像头 在线' : '摄像头 离线');
  }
  function startStream(){
    setCamOnline(false);
    lastCamOk = 0;
    vid.src = '/stream?t=' + Date.now();
  }
  vid.addEventListener('load', function(){
    if (vid.naturalWidth > 0){ lastCamOk = performance.now(); setCamOnline(true); }
  });
  vid.addEventListener('error', function(){
    setCamOnline(false);
    setTimeout(startStream, 2000);       // ESP32 重启/断开后自动重连
  });
  setInterval(function(){
    if (!camReady && vid.naturalWidth > 0){ lastCamOk = performance.now(); setCamOnline(true); }
  }, 500);

  // ---------- 抓拍 / 下载（直接从当前视频帧截取，不打断视频流） ----------
  function grabBlob(cb){
    if (!camReady || vid.naturalWidth === 0) return;
    var c = document.createElement('canvas');
    c.width = vid.naturalWidth; c.height = vid.naturalHeight;
    c.getContext('2d').drawImage(vid, 0, 0, c.width, c.height);
    c.toBlob(cb, 'image/jpeg', 0.92);
  }
  function stamp(){
    var d = new Date();
    return '' + d.getFullYear() + pad2(d.getMonth() + 1) + pad2(d.getDate()) + '_' + pad2(d.getHours()) + pad2(d.getMinutes()) + pad2(d.getSeconds());
  }
  $('btnShot').addEventListener('click', function(){
    grabBlob(function(b){
      if (!b) return;
      var u = URL.createObjectURL(b);
      var w = window.open(u, '_blank');
      if (!w){ var a = document.createElement('a'); a.href = u; a.download = 'OV5640_' + stamp() + '.jpg'; a.click(); }
      setTimeout(function(){ URL.revokeObjectURL(u); }, 60000);
    });
  });
  $('btnDown').addEventListener('click', function(){
    grabBlob(function(b){
      if (!b) return;
      var u = URL.createObjectURL(b);
      var a = document.createElement('a'); a.href = u; a.download = 'OV5640_' + stamp() + '.jpg';
      document.body.appendChild(a); a.click(); document.body.removeChild(a);
      setTimeout(function(){ URL.revokeObjectURL(u); }, 5000);
    });
  });

  // ---------- 启停控制 ----------
  $('btnRun').addEventListener('click', function(){
    running = !running;
    var btn = this, chip = $('liveChip');
    if (running){
      btn.textContent = '暂停识别'; btn.classList.remove('paused');
      chip.classList.remove('paused'); $('liveTxt').textContent = 'LIVE';
      if (lm) hideHint(); else loadModel();
      sendCode(current);
    } else {
      btn.textContent = '继续识别'; btn.classList.add('paused');
      chip.classList.add('paused'); $('liveTxt').textContent = 'PAUSED';
      setHint('loading', '识别已暂停', '画面仍在实时预览，点击「继续识别」恢复表情识别。');
      $('hintSpin').style.display = 'none';
      clearOverlay();
    }
  });

  // ---------- 定期同步（防止某次回传丢失） ----------
  setInterval(function(){
    if (running && current && LABELS[current.label].code !== lastAcked) sendCode(current);
  }, 2000);

  // ---------- 启动 ----------
  resizeOverlay();
  renderResult();
  renderBars(null);
  startStream();
  loadModel();
  setInterval(tick, 55);

  // 调试钩子（不影响正常使用）
  window.__emo = { get state(){ return { current:current, smoothing:smoothing, running:running, modelReady:!!lm, camReady:camReady, lastAcked:lastAcked }; } };
})();
</script>
</body>
</html>
)rawliteral";

// 返回首页
static esp_err_t index_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, INDEX_HTML, strlen(INDEX_HTML));
}

// 表情代号回传：GET /emo?code=2&s=0.93  →  串口打印 EMO:02,HAPPY,0.93
static esp_err_t emo_handler(httpd_req_t *req) {
  char query[128] = {0}, val[24] = {0};
  int code = -1;
  float score = 0.0f;

  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (httpd_query_key_value(query, "code", val, sizeof(val)) == ESP_OK) code = atoi(val);
    if (httpd_query_key_value(query, "s", val, sizeof(val)) == ESP_OK)    score = (float)atof(val);
  }

  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  if (code < 0 || code > EMO_MAX) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"bad code\"}", HTTPD_RESP_USE_STRLEN);
  }

  emitEmo(code, score);   // 只有代号变化才打印，重复请求只应答不刷屏

  char resp[96];
  int n = snprintf(resp, sizeof(resp), "{\"ok\":true,\"code\":%d,\"label\":\"%s\"}", code, emoName(code));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, resp, n);
}

// 状态查询：GET /status
static esp_err_t status_handler(httpd_req_t *req) {
  char resp[160];
  int code = g_lastCode < 0 ? 0 : g_lastCode;
  int n = snprintf(resp, sizeof(resp),
                   "{\"code\":%d,\"label\":\"%s\",\"score\":%.2f,\"events\":%lu,\"uptime\":%lu}",
                   code, emoName(code), (double)g_lastScore,
                   (unsigned long)g_emoEvents, (unsigned long)(millis() / 1000));
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, resp, n);
}

// 抓拍单张图片（页面内显示）
static esp_err_t capture_handler(httpd_req_t *req) {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  esp_err_t res = httpd_resp_send(req, (const char *)fb->buf, fb->len);
  esp_camera_fb_return(fb);
  return res;
}

// 下载图片
static esp_err_t download_handler(httpd_req_t *req) {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=OV5640_photo.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  esp_err_t res = httpd_resp_send(req, (const char *)fb->buf, fb->len);
  esp_camera_fb_return(fb);
  return res;
}

// MJPEG 实时视频流
static esp_err_t stream_handler(httpd_req_t *req) {
  static const char* BOUNDARY = "\r\n--123456789000000000000987654321\r\n";
  static const char* PART_HDR = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

  httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=123456789000000000000987654321");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  char part_buf[64];
  while (true) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      delay(30);
      continue;
    }

    size_t hlen = snprintf(part_buf, sizeof(part_buf), PART_HDR, fb->len);
    esp_err_t res = httpd_resp_send_chunk(req, BOUNDARY, strlen(BOUNDARY));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, part_buf, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);

    esp_camera_fb_return(fb);

    if (res != ESP_OK) break;   // 浏览器已断开
  }
  return ESP_OK;
}

// 数据通道 :80 —— 页面、拍照、MJPEG 实时视频流
void startCameraServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port = 32768;
  config.max_open_sockets = 4;     // 页面 + 视频流等
  config.lru_purge_enable = true;

  httpd_uri_t uri_index    = { "/",        HTTP_GET, index_handler,    NULL };
  httpd_uri_t uri_capture  = { "/capture", HTTP_GET, capture_handler,  NULL };
  httpd_uri_t uri_download = { "/download",HTTP_GET, download_handler, NULL };
  httpd_uri_t uri_stream   = { "/stream",  HTTP_GET, stream_handler,   NULL };

  if (httpd_start(&stream_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(stream_httpd, &uri_index);
    httpd_register_uri_handler(stream_httpd, &uri_capture);
    httpd_register_uri_handler(stream_httpd, &uri_download);
    httpd_register_uri_handler(stream_httpd, &uri_stream);
    Serial.println("HTTP 数据通道已启动: :80");
  } else {
    Serial.println("HTTP 数据通道启动失败");
  }
}

// 控制通道 :81 —— 专门接收网页回传的表情代号并打印串口
// 与视频流分开成两个 HTTP 服务，视频流长时间占用连接时也不会阻塞代号回传
void startControlServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 81;
  config.ctrl_port = 32769;
  config.max_open_sockets = 4;
  config.lru_purge_enable = true;

  httpd_uri_t uri_emo    = { "/emo",    HTTP_GET, emo_handler,    NULL };
  httpd_uri_t uri_status = { "/status", HTTP_GET, status_handler, NULL };

  if (httpd_start(&ctrl_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(ctrl_httpd, &uri_emo);
    httpd_register_uri_handler(ctrl_httpd, &uri_status);
    Serial.println("HTTP 控制通道已启动: :81");
  } else {
    Serial.println("HTTP 控制通道启动失败");
  }
}

void setup() {
  Serial.begin(115200);
  Serial.setDebugOutput(false);   // 关闭 ESP-IDF 调试日志，保持串口只输出干净的代号行
  delay(1000);

  Serial.println();
  Serial.println("==== ESP32-S3 + OV5640 表情识别模式 ====");
  Serial.printf("Flash %uMB  PSRAM %uMB  psramFound=%d\n",
                ESP.getFlashChipSize() / 1048576,
                ESP.getPsramSize() / 1048576,
                psramFound());

  if (!psramFound()) {
    Serial.println("FAIL: 请把工具菜单 PSRAM 设置为 OPI PSRAM");
    return;
  }

  // 摄像头初始化（沿用已验证成功的配置）
  cfg.ledc_channel = LEDC_CHANNEL_0;
  cfg.ledc_timer   = LEDC_TIMER_0;
  cfg.pin_d0 = D0; cfg.pin_d1 = D1; cfg.pin_d2 = D2; cfg.pin_d3 = D3;
  cfg.pin_d4 = D4; cfg.pin_d5 = D5; cfg.pin_d6 = D6; cfg.pin_d7 = D7;
  cfg.pin_xclk = XCLK;   cfg.pin_pclk  = PCLK;
  cfg.pin_vsync = VSYNC; cfg.pin_href  = HREF;
  cfg.pin_sscb_sda = SIOD; cfg.pin_sscb_scl = SIOC;
  cfg.pin_pwdn = PWDN;   cfg.pin_reset = RESET;
  cfg.xclk_freq_hz = 20000000;
  cfg.pixel_format = PIXFORMAT_JPEG;
  cfg.frame_size   = FRAMESIZE_QVGA;   // 640x480，流量适中更流畅FRAMESIZE_P_FHD  FRAMESIZE_VGA
  cfg.jpeg_quality = 12;
  cfg.fb_count     = 1;
  cfg.fb_location  = CAMERA_FB_IN_PSRAM;
  cfg.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;

  esp_err_t err = esp_camera_init(&cfg);
  Serial.printf("esp_camera_init = 0x%x\n", err);
  if (err != ESP_OK) {
    Serial.println("FAIL: 摄像头初始化失败");
    return;
  }
  sensor_t *s = esp_camera_sensor_get();
  Serial.printf("PID = 0x%04X (OV5640 应为 0x5640)\n", s->id.PID);

  // 连接 Wi-Fi
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);   // 关闭省电，避免视频流卡顿
  WiFi.begin(ssid, password);
  Serial.printf("正在连接 Wi-Fi: %s", ssid);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 12000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Wi-Fi 已连接，请在浏览器打开: http://");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("Wi-Fi 连接超时，切换为热点模式（浏览器需另行联网下载模型）");
    WiFi.mode(WIFI_AP);
    WiFi.softAP(ap_ssid, ap_pass);
    Serial.printf("热点: %s  密码: %s\n", ap_ssid, ap_pass);
    Serial.print("请连上该热点后访问: http://");
    Serial.println(WiFi.softAPIP()); // 通常是 192.168.4.1
  }

  // 串口代号说明（给电脑端解析参考）
  Serial.println("串口代号: 00=NONE 01=NEUTRAL 02=HAPPY 03=SAD 04=ANGRY 05=SURPRISED 06=WINK");
  Serial.println("输出格式: EMO:02,HAPPY,0.93");

  startCameraServer();
  startControlServer();
}

void loop() {
  delay(1000);
}
