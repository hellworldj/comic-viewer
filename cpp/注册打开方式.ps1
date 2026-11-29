# 把「连续看图C++」注册为图片文件的可用打开方式（只写 HKCU，不需要管理员权限）
# 用法：
#   .\注册打开方式.ps1            # 注册
#   .\注册打开方式.ps1 -Unregister  # 撤销
param([switch]$Unregister)

$ErrorActionPreference = 'Stop'
$exe = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'dist\连续看图C++.exe'
if (-not (Test-Path -LiteralPath $exe)) { throw "找不到 exe：$exe" }

$progId = 'DoubaoImageViewer.Image'
$exts = 'jpg', 'jpeg', 'jpe', 'jfif', 'png', 'bmp', 'gif', 'webp', 'tif', 'tiff', 'ico', 'jxr', 'wdp'
$classes = 'HKCU:\Software\Classes'
$appKey = "$classes\Applications\连续看图C++.exe"

function RegAdd([string[]]$a) { & reg.exe add @a 2>&1 | Out-Null }

if ($Unregister) {
    foreach ($e in $exts) {
        & reg.exe delete "HKCU\Software\Classes\.$e\OpenWithProgids" /v $progId /f 2>&1 | Out-Null
    }
    & reg.exe delete "HKCU\Software\Classes\$progId" /f 2>&1 | Out-Null
    & reg.exe delete "HKCU\Software\Classes\Applications\连续看图C++.exe" /f 2>&1 | Out-Null
    Write-Host "已撤销注册。" -ForegroundColor Yellow
} else {
    $cmd = '"' + $exe + '" "%1"'
    # ProgID：双击/打开方式都用这个描述
    RegAdd @("HKCU\Software\Classes\$progId", '/ve', '/t', 'REG_SZ', '/d', '图片文件（连续看图C++）', '/f')
    RegAdd @("HKCU\Software\Classes\$progId", '/v', 'AppUserModelID', '/t', 'REG_SZ', '/d', 'Doubao.PictureViewer', '/f')
    RegAdd @("HKCU\Software\Classes\$progId\DefaultIcon", '/ve', '/t', 'REG_SZ', '/d', "$exe,0", '/f')
    RegAdd @("HKCU\Software\Classes\$progId\shell\open\command", '/ve', '/t', 'REG_SZ', '/d', $cmd, '/f')

    # 出现在「打开方式」列表里
    foreach ($e in $exts) {
        RegAdd @("HKCU\Software\Classes\.$e\OpenWithProgids", '/v', $progId, '/t', 'REG_SZ', '/d', '', '/f')
    }

    # Applications 条目（老式程序也靠这个被识别）
    RegAdd @("HKCU\Software\Classes\Applications\连续看图C++.exe", '/v', 'FriendlyAppName', '/t', 'REG_SZ', '/d', '连续看图C++', '/f')
    RegAdd @("HKCU\Software\Classes\Applications\连续看图C++.exe\shell\open\command", '/ve', '/t', 'REG_SZ', '/d', $cmd, '/f')

    # 通知资源管理器刷新关联
    Add-Type -Namespace Shell -Name Api -MemberDefinition '[DllImport("shell32.dll")] public static extern void SHChangeNotify(int eventId, int flags, System.IntPtr item1, System.IntPtr item2);'
    [Shell.Api]::SHChangeNotify(0x08000000, 0x1000, [IntPtr]::Zero, [IntPtr]::Zero)

    Write-Host "已注册：「连续看图C++」现在出现在图片的右键「打开方式」里。" -ForegroundColor Green
    Write-Host "想设为默认：右键任意图片 → 打开方式 → 选择其他应用 → 连续看图C++ → 勾选「始终使用此应用」。" -ForegroundColor Gray
}
