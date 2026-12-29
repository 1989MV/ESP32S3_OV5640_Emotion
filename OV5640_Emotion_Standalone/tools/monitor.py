# 串口日志查看（默认 COM6 @ 115200）
# 用法：python tools\monitor.py [端口] [秒数]
#   秒数省略或为 0 表示一直输出，按 Ctrl+C 结束
import sys
import time
import codecs
import serial

port = sys.argv[1] if len(sys.argv) > 1 else "COM6"
secs = float(sys.argv[2]) if len(sys.argv) > 2 else 0

try:
    ser = serial.Serial(port, 115200, timeout=0.2)
except Exception as e:
    print(f"无法打开串口 {port}: {e}")
    print("请检查：USB 线是否接好、端口是否被其他串口工具占用、端口号是否写对")
    sys.exit(1)

print(f"[monitor] 已打开 {port} @115200，Ctrl+C 结束", flush=True)
dec = codecs.getincrementaldecoder("utf-8")("replace")
buf = ""
t0 = time.time()
try:
    while secs <= 0 or time.time() - t0 < secs:
        data = ser.read(4096)
        if not data:
            continue
        buf += dec.decode(data)
        while "\n" in buf:
            line, buf = buf.split("\n", 1)
            print(line.rstrip("\r"), flush=True)
except KeyboardInterrupt:
    pass
finally:
    ser.close()
    print("\n[monitor] 已关闭串口", flush=True)
