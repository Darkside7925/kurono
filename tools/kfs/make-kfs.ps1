# make-kfs.ps1: makes KURONO.KFS, the store Kurono keeps files and settings in, on the mounted KURONO partition.
#   powershell -ExecutionPolicy Bypass -File make-kfs.ps1 E: [-Mb 700] [-LeaveMb 128] [-CheckOnly]
# Without -Mb: all the room there is except LeaveMb, at most 4095 MB. No admin rights and no raw disk access; the only
# thing written is the new file. It appears under its real name only when it is complete and checked.
param([Parameter(Mandatory=$true)][string]$Drive, [int]$Mb = 0, [int]$LeaveMb = 128, [switch]$CheckOnly, [string]$TestFolder = '')
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System; using System.IO; using System.Runtime.InteropServices; using Microsoft.Win32.SafeHandles;
public static class KfsRuns {
  [DllImport("kernel32", SetLastError=true)] static extern bool DeviceIoControl(SafeFileHandle h, uint c, ref long i, int il, IntPtr o, int ol, out int got, IntPtr ov);
  // pieces of the file on the disk, and the clusters of the biggest one
  public static long[] Get(string path) {
    long pieces = 0, big = 0, total = 0, prev = -1, cur = 0, vcn = 0; int got; IntPtr b = Marshal.AllocHGlobal(65536);
    try { using (var f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
      while (true) {
        bool ok = DeviceIoControl(f.SafeFileHandle, 0x00090073, ref vcn, 8, b, 65536, out got, IntPtr.Zero);
        int e = Marshal.GetLastWin32Error();
        if (!ok && e == 38) break;
        if (!ok && e != 234) throw new IOException("retrieval pointers: error " + e);
        int n = Marshal.ReadInt32(b); long at = Marshal.ReadInt64(b, 8);
        for (int k = 0; k < n; k++) {
          long nx = Marshal.ReadInt64(b, 16 + 16 * k), lcn = Marshal.ReadInt64(b, 24 + 16 * k);
          if (lcn < 0) throw new IOException("the file has holes");
          if (lcn == prev) cur += nx - at; else { pieces++; cur = nx - at; }
          if (cur > big) big = cur;
          prev = lcn + nx - at; total += nx - at; at = nx;
        }
        vcn = at; if (ok) break;
      } } finally { Marshal.FreeHGlobal(b); }
    return new long[] { pieces, big, total };
  }
  public static void Fill(string path, long size) {
    var z = new byte[4 << 20];
    using (var f = new FileStream(path, FileMode.Open, FileAccess.Write, FileShare.Read, 1 << 20, FileOptions.WriteThrough)) {
      for (long o = 0; o < size; o += z.Length) f.Write(z, 0, (int)Math.Min(z.Length, size - o));
      f.Flush(true);
    }
  }
  // 0 empty, 1 a store, 2 something else; every: read the whole file
  public static int Look(string path, bool every) {
    var b = new byte[4 << 20]; int kind = 0; bool first = true;
    using (var f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite)) {
      while (true) {
        int n = f.Read(b, 0, b.Length); if (n <= 0) break;
        if (first && n >= 4 && BitConverter.ToUInt32(b, 0) == 0x4B465332) return 1;
        first = false;
        for (int i = 0; i < n; i++) if (b[i] != 0) return 2;
        if (!every) break;
      }
    }
    return kind;
  }
}
'@
function Stop-Kfs($m) { Write-Host "STOP: $m"; exit 2 }
$d = $Drive.TrimEnd('\').TrimEnd(':') + ':'
$v = Get-CimInstance Win32_LogicalDisk -Filter "DeviceID='$d'"
if (-not $v) { Stop-Kfs "no drive $d" }
$root = "$d\"
if ($TestFolder) { $root = $TestFolder }
elseif ($v.FileSystem -ne 'FAT32') { Stop-Kfs "$d is $($v.FileSystem), not FAT32" }
elseif ($v.VolumeName -ne 'KURONO') { Stop-Kfs "$d is labelled '$($v.VolumeName)', not KURONO" }
$dst = Join-Path $root 'KURONO.KFS'; $tmp = Join-Path $root 'KFSNEW.TMP'
function Show-Kfs {
  $r = [KfsRuns]::Get($dst); $k = [KfsRuns]::Look($dst, $false); $len = (Get-Item -LiteralPath $dst -Force).Length
  $what = @('empty, ready for the first start', 'a store with saved files', 'NOT a store: Kurono writes over it')[$k]
  Write-Host ("{0}: {1} MB, {2} piece(s), {3}; {4} MB free beside it" -f $dst, [math]::Round($len / 1MB, 1), $r[0], $what, [math]::Floor((Get-PSDrive $d.TrimEnd(':')).Free / 1MB))
  if ($r[0] -ne 1) { Write-Host 'NOT USABLE: Kurono needs it in one piece'; exit 1 }
  Write-Host 'USABLE'
}
if ($CheckOnly) { if (-not (Test-Path -LiteralPath $dst)) { Stop-Kfs "no $dst" }; Show-Kfs; exit 0 }
if (Test-Path -LiteralPath $dst) { Stop-Kfs "$dst is there already, nothing was changed" }
foreach ($n in 'KURONO.OLD', 'DATAFS.CFG', 'KBRESTOR.JNL', 'KFSNEW.TMP') { if (Test-Path -LiteralPath (Join-Path $root $n)) { Stop-Kfs "$n exists: look at that first" } }
$free = [math]::Floor($v.FreeSpace / 1MB); $room = $free - $LeaveMb
$want = if ($Mb) { $Mb } else { [math]::Min(4095, $room) }
if ($want -gt 4095) { Stop-Kfs 'at most 4095 MB, a FAT32 file ends below 4 GiB' }
if ($want -lt 64 -or $want -gt $room) { Stop-Kfs "$free MB free, $LeaveMb MB stay free, $want MB asked: too little room" }
$done = $false
try {
  for ($turn = 0; $turn -lt 3 -and -not $done; $turn++) {
    $size = [long]$want * 1MB
    $f = New-Object IO.FileStream($tmp, [IO.FileMode]::CreateNew, [IO.FileAccess]::ReadWrite)
    try { $f.SetLength($size); $f.Flush($true) } finally { $f.Close() }
    $r = [KfsRuns]::Get($tmp)
    if ($r[0] -eq 1) { $done = $true; break }
    $big = [math]::Floor($r[1] * ($size / $r[2]) / 1MB)
    Remove-Item -LiteralPath $tmp -Force
    Write-Host "$want MB came out in $($r[0]) pieces, the biggest $big MB"
    if ($Mb -or $big -lt 64) { Stop-Kfs "no room in one piece for $want MB; ask for -Mb $big, or make room" }
    $want = $big
  }
  if (-not $done) { Stop-Kfs 'no room in one piece in three tries' }
  $done = $false
  [KfsRuns]::Fill($tmp, $size)
  $r = [KfsRuns]::Get($tmp)
  if ($r[0] -ne 1) { throw 'the finished file is not in one piece' }
  if ((Get-Item -LiteralPath $tmp).Length -ne $size) { throw 'wrong size' }
  if ([KfsRuns]::Look($tmp, $true) -ne 0) { throw 'the zeros did not read back' }
  Rename-Item -LiteralPath $tmp -NewName 'KURONO.KFS'
  $done = $true
} finally { if (-not $done -and (Test-Path -LiteralPath $tmp)) { Remove-Item -LiteralPath $tmp -Force } }
Show-Kfs
Write-Host 'Now use Restart (not Shut down) to leave Windows, so it does not keep an old picture of this partition.'
