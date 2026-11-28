param(
  [string]$Exe = "dist\viewer3.exe",
  [string]$Path = "",
  [string]$Out = "docs\t.png",
  [int[]]$Cmd = @(),
  [int]$Wid = 1300,
  [int]$Hei = 900,
  [int]$WaitMs = 2500,
  [int]$Wheels = 0,
  [int]$CtrlWheel = 0,
  [switch]$Dbl,
  [switch]$Close
)
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System;
using System.Runtime.InteropServices;
public class W {
  public struct RECT { public int Left, Top, Right, Bottom; }
  public struct POINT { public int X, Y; }
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int cx, int cy, uint f);
  [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern IntPtr GetDC(IntPtr h);
  [DllImport("user32.dll")] public static extern int ReleaseDC(IntPtr h, IntPtr dc);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, IntPtr extra);
  [DllImport("gdi32.dll")] public static extern bool BitBlt(IntPtr dst, int x, int y, int w, int h, IntPtr src, int sx, int sy, uint rop);
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  public static IntPtr Find(uint pid) {
    IntPtr found = IntPtr.Zero; long best = 0;
    EnumWindows(new EnumProc((h, l) => {
      uint p; GetWindowThreadProcessId(h, out p);
      if (p == pid && IsWindowVisible(h)) {
        RECT r;
        if (GetWindowRect(h, out r)) {
          long a = (long)(r.Right - r.Left) * (r.Bottom - r.Top);
          if (a > best) { best = a; found = h; }
        }
      }
      return true;
    }), IntPtr.Zero);
    return found;
  }
}
'@
[W]::SetProcessDPIAware() | Out-Null
$argList = @()
if ($Path -ne "") { $argList += $Path }
$proc = Start-Process -FilePath $Exe -ArgumentList $argList -PassThru
Start-Sleep -Milliseconds $WaitMs
$hwnd = [W]::Find([uint32]$proc.Id)
if ($hwnd -eq [IntPtr]::Zero) { Write-Output "NO_WINDOW"; exit 1 }
[W]::SetWindowPos($hwnd, [IntPtr]::Zero, 80, 40, $Wid, $Hei, 0x40) | Out-Null
Start-Sleep -Milliseconds 1500
foreach ($c in $Cmd) {
  [W]::SendMessage($hwnd, 0x0111, [IntPtr]$c, [IntPtr]::Zero) | Out-Null
  Start-Sleep -Milliseconds 2600
}
$cr0 = New-Object W+RECT
[W]::GetClientRect($hwnd, [ref]$cr0) | Out-Null
$pt = New-Object W+POINT
$pt.X = [int]($cr0.Right / 2)
$pt.Y = [int]($cr0.Bottom / 2) - 60
[W]::ClientToScreen($hwnd, [ref]$pt) | Out-Null
$lp = [IntPtr](($pt.Y -shl 16) -bor $pt.X)
if ($CtrlWheel -gt 0) {
  [W]::keybd_event(0x11, 0, 0, [IntPtr]::Zero)
  Start-Sleep -Milliseconds 120
  for ($i = 0; $i -lt $CtrlWheel; $i++) {
    [W]::SendMessage($hwnd, 0x020A, [IntPtr](120 * 65536), $lp) | Out-Null
    Start-Sleep -Milliseconds 400
  }
  [W]::keybd_event(0x11, 0, 2, [IntPtr]::Zero)
  Start-Sleep -Milliseconds 2600
}
if ($Wheels -gt 0) {
  for ($i = 0; $i -lt $Wheels; $i++) {
    [W]::SendMessage($hwnd, 0x020A, [IntPtr]::new(-120 * 65536), $lp) | Out-Null
    Start-Sleep -Milliseconds 200
  }
  Start-Sleep -Milliseconds 2200
}
if ($Dbl) {
  $cr2 = New-Object W+RECT
  [W]::GetClientRect($hwnd, [ref]$cr2) | Out-Null
  $cx = [int]($cr2.Right / 2); $cy = [int]($cr2.Bottom / 2)
  $lp2 = [IntPtr](($cy -shl 16) -bor $cx)
  [W]::SendMessage($hwnd, 0x0203, [IntPtr]1, $lp2) | Out-Null
  Start-Sleep -Milliseconds 1500
}
if ($Close) {
  [W]::SendMessage($hwnd, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null
  Start-Sleep -Milliseconds 1600
  Write-Output 'CLOSED'
  exit 0
}
$cr = New-Object W+RECT
[W]::GetClientRect($hwnd, [ref]$cr) | Out-Null
$cw = $cr.Right; $ch = $cr.Bottom
$dc = [W]::GetDC($hwnd)
$bmp = [System.Drawing.Bitmap]::new([int]$cw, [int]$ch)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
[W]::BitBlt($hdc, 0, 0, $cw, $ch, $dc, 0, 0, 0x00CC0020) | Out-Null
[W]::ReleaseDC($hwnd, $dc) | Out-Null
$g.ReleaseHdc($hdc)
$g.Dispose()
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Output "OK client=${cw}x${ch}"
Start-Sleep -Milliseconds 300
Stop-Process -Id $proc.Id -Force
