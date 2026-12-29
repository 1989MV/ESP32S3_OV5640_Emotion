# 独立版固件一键编译 / 烧录脚本（Windows PowerShell）
# 用法：
#   .\tools\build.ps1            # 只编译
#   .\tools\build.ps1 -Flash     # 编译并烧录整个固件（bootloader + 分区表 + otadata + app，不动 NVS）
#   .\tools\build.ps1 -FlashApp  # 只烧录 app 分区（0x10000，保留启动槽位设置）
param(
    [switch]$Flash,
    [switch]$FlashApp,
    [string]$Port = "COM6"
)

$ErrorActionPreference = "Continue"
$Root    = Split-Path -Parent $PSScriptRoot
$IdfPath = if ($env:IDF_PATH) { $env:IDF_PATH } else { "D:\esp\full\esp-idf-v5.5.7" }
$ToolsPath = if ($env:IDF_TOOLS_PATH) { $env:IDF_TOOLS_PATH } else { "D:\esp\espressif" }
$PyEnv   = Join-Path $ToolsPath "python_env\idf5.5_py3.11_env"
$Py      = Join-Path $PyEnv "Scripts\python.exe"

$env:IDF_PATH = $IdfPath
$env:IDF_TOOLS_PATH = $ToolsPath
$env:IDF_PYTHON_ENV_PATH = $PyEnv
$env:ESP_ROM_ELF_DIR = (Join-Path $ToolsPath "tools\esp-rom-elfs") + "\"
# 自动找 esp-rom-elfs 版本目录
$romDir = Get-ChildItem (Join-Path $ToolsPath "tools\esp-rom-elfs") -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
if ($romDir) { $env:ESP_ROM_ELF_DIR = $romDir.FullName + "\" }
$romBase = Join-Path $ToolsPath "tools\esp-rom-elfs"
if (Test-Path $romBase) {
    $romDir = Get-ChildItem $romBase -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($romDir) { $env:ESP_ROM_ELF_DIR = $romDir.FullName + "\" }
}
$xtensaDir = (Get-ChildItem (Join-Path $ToolsPath "tools\xtensa-esp-elf") -Directory | Select-Object -First 1).FullName
$cmakeDir  = (Get-ChildItem (Join-Path $ToolsPath "tools\cmake") -Directory | Select-Object -First 1).FullName
$ninjaDir  = (Get-ChildItem (Join-Path $ToolsPath "tools\ninja") -Directory | Select-Object -First 1).FullName
$prepend = @(
    (Join-Path $PyEnv "Scripts"),
    (Join-Path $IdfPath "tools"),
    (Join-Path $xtensaDir "xtensa-esp-elf\bin"),
    (Join-Path $cmakeDir "bin"),
    $ninjaDir
)
$env:PATH = ($prepend -join ";") + ";" + $env:PATH

& $Py (Join-Path $IdfPath "tools\idf.py") -C $Root build 2>&1 | Select-Object -Last 12
$rc = $LASTEXITCODE
Write-Host "BUILD_RC=$rc"
if ($rc -ne 0) { exit $rc }

$b = Join-Path $Root "build"
if ($Flash) {
    & $Py -m esptool --chip esp32s3 -p $Port -b 460800 --before default_reset --after hard_reset write_flash `
        --flash_mode dio --flash_size 16MB --flash_freq 80m `
        0x0 "$b\bootloader\bootloader.bin" `
        0x8000 "$b\partition_table\partition-table.bin" `
        0xe000 "$b\ota_data_initial.bin" `
        0x10000 "$b\ov5640_emotion_standalone.bin" 2>&1 | Select-Object -Last 4
    Write-Host "FLASH_RC=$LASTEXITCODE"
} elseif ($FlashApp) {
    & $Py -m esptool --chip esp32s3 -p $Port -b 460800 --before default_reset --after hard_reset write_flash `
        --flash_mode dio --flash_size 16MB --flash_freq 80m `
        0x10000 "$b\ov5640_emotion_standalone.bin" 2>&1 | Select-Object -Last 3
    Write-Host "FLASH_RC=$LASTEXITCODE"
}
