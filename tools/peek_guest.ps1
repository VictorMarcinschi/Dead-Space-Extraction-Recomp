# peek_guest.ps1 -ProcId <pid>: read-only access to a running rfom.exe's guest memory (finds the
# 4 GB + 64 KB reservation). Dot-source it, then use R32 <addr> / Dump <addr> <words> / Hex <v>:
#   . tools\peek_guest.ps1 -ProcId 1234; Dump 0xD0018100 4
param([int]$ProcId)
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class Peek {
  [StructLayout(LayoutKind.Sequential)] public struct MBI { public IntPtr BaseAddress, AllocationBase; public uint AllocationProtect; public uint pad0; public IntPtr RegionSize; public uint State, Protect, Type, pad1; }
  [DllImport("kernel32.dll")] public static extern IntPtr OpenProcess(uint a, bool i, int pid);
  [DllImport("kernel32.dll")] public static extern IntPtr VirtualQueryEx(IntPtr h, IntPtr a, out MBI m, IntPtr len);
  [DllImport("kernel32.dll")] public static extern bool ReadProcessMemory(IntPtr h, IntPtr a, byte[] b, IntPtr n, out IntPtr r);
  public static IntPtr H; public static long Base;
  public static void Open(int pid) { H = OpenProcess(0x0410, false, pid); }
  public static long FindBase() {
    long a = 0; long curBase = -1, sum = 0; MBI m;
    while (VirtualQueryEx(H, (IntPtr)a, out m, (IntPtr)Marshal.SizeOf(typeof(MBI))) != IntPtr.Zero) {
      long ab = (long)m.AllocationBase;
      if (m.State != 0x10000 && ab != 0) { if (ab != curBase) { curBase = ab; sum = 0; } sum += (long)m.RegionSize; if (sum == (1L << 32) + (1L << 16)) { Base = curBase; return Base; } }
      a = (long)m.BaseAddress + (long)m.RegionSize; if (a >= (1L << 47)) break;
    }
    return 0;
  }
  public static byte[] Read(uint ga, int n) { var b = new byte[n]; IntPtr r; if (!ReadProcessMemory(H, (IntPtr)(Base + ga), b, (IntPtr)n, out r)) return null; return b; }
  public static uint R32(uint ga) { var b = Read(ga, 4); if (b == null) return 0xDEADDEAD; return (uint)(b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]); }
  // A snapshot of [lo, lo+len) read in 64 KB pages; unreadable pages stay zero.
  public static byte[] Snap(uint lo, uint len) {
    var all = new byte[len]; IntPtr r; var page = new byte[0x10000];
    for (uint o = 0; o < len; o += 0x10000) {
      uint n = Math.Min(0x10000u, len - o);
      if (ReadProcessMemory(H, (IntPtr)(Base + lo + o), page, (IntPtr)n, out r)) Buffer.BlockCopy(page, 0, all, (int)o, (int)n);
    }
    return all;
  }
  // Snapshot straight to a file (large ranges); returns the bytes written.
  public static long SnapFile(uint lo, uint len, string path) {
    IntPtr r; var page = new byte[0x10000]; var zero = new byte[0x10000];
    using (var f = System.IO.File.Create(path)) {
      for (uint o = 0; o < len; o += 0x10000) {
        uint n = Math.Min(0x10000u, len - o);
        if (ReadProcessMemory(H, (IntPtr)(Base + lo + o), page, (IntPtr)n, out r)) f.Write(page, 0, (int)n); else f.Write(zero, 0, (int)n);
      }
      return f.Length;
    }
  }
  // Clocks over three snapshot files; each snapshot's read time is interpolated per address from
  // its start / end times (ts[2k], ts[2k+1]). kind f32 / u32 / f64. rate: expected advance per
  // second of wall time (1 = a seconds clock, 30 = a 30 Hz counter).
  public static string ClocksFiles(string[] paths, uint lo, double[] ts, double rate, double tol, string kind, int max) {
    var a = System.IO.File.ReadAllBytes(paths[0]); var b = System.IO.File.ReadAllBytes(paths[1]); var c = System.IO.File.ReadAllBytes(paths[2]);
    var sb = new System.Text.StringBuilder(); int n = 0; int step = kind == "f64" ? 8 : 4;
    for (int i = 0; i + step <= a.Length && n < max; i += step) {
      double fr = (double)i / a.Length;
      double t0 = ts[0] + fr * (ts[1] - ts[0]), t1 = ts[2] + fr * (ts[3] - ts[2]), t2 = ts[4] + fr * (ts[5] - ts[4]);
      double x, y, z;
      if (kind == "u32") { x = U(a, i); y = U(b, i); z = U(c, i); }
      else if (kind == "f64") { x = D(a, i); y = D(b, i); z = D(c, i); }
      else { x = F(a, i); y = F(b, i); z = F(c, i); }
      if (double.IsNaN(x) || double.IsNaN(y) || double.IsNaN(z) || double.IsInfinity(x)) continue;
      double d1 = (t1 - t0) * rate, d2 = (t2 - t1) * rate;
      if (Math.Abs((y - x) - d1) <= tol * d1 && Math.Abs((z - y) - d2) <= tol * d2) { sb.AppendFormat("{0:X8} {1} {2} {3}  (rate {4:F3}, {5:F3})\n", lo + (uint)i, x, y, z, (y - x) / (t1 - t0), (z - y) / (t2 - t1)); n++; }
    }
    return sb.ToString();
  }
  static double D(byte[] b, int i) { var t = new byte[8]; for (int k = 0; k < 8; k++) t[k] = b[i + 7 - k]; return BitConverter.ToDouble(t, 0); }
  static float F(byte[] b, int i) { return BitConverter.ToSingle(new byte[] { b[i + 3], b[i + 2], b[i + 1], b[i] }, 0); }
  static uint U(byte[] b, int i) { return (uint)(b[i] << 24 | b[i + 1] << 16 | b[i + 2] << 8 | b[i + 3]); }
  // Words whose big-endian float grew by d1 (a -> b) and d2 (b -> c) within tol (relative): game
  // clocks in seconds. kind "u32": integer counters, d = expected increments.
  public static string Clocks(uint lo, byte[] a, byte[] b, byte[] c, double d1, double d2, double tol, string kind, int max) {
    var sb = new System.Text.StringBuilder(); int n = 0;
    for (int i = 0; i + 4 <= a.Length && n < max; i += 4) {
      double x, y, z;
      if (kind == "u32") { x = U(a, i); y = U(b, i); z = U(c, i); }
      else { x = F(a, i); y = F(b, i); z = F(c, i); if (double.IsNaN(x) || double.IsNaN(y) || double.IsNaN(z)) continue; }
      double e1 = y - x, e2 = z - y;
      if (Math.Abs(e1 - d1) <= tol * d1 && Math.Abs(e2 - d2) <= tol * d2) { sb.AppendFormat("{0:X8} {1} {2} {3}\n", lo + (uint)i, x, y, z); n++; }
    }
    return sb.ToString();
  }
}
'@
[Peek]::Open($ProcId)
$base = [Peek]::FindBase()
"guest base: 0x{0:X}" -f $base
function R32([long]$a) { [Peek]::R32([uint32]($a -band 0xFFFFFFFFL)) }
function Hex($v) { '{0:X8}' -f $v }
function Dump([long]$a, [int]$words) { for ($i = 0; $i -lt $words; $i += 4) { $s = ('{0:X8}:' -f ($a + 4 * $i)); for ($k = 0; $k -lt 4 -and $i + $k -lt $words; $k++) { $s += ' ' + (Hex (R32 ($a + 4 * ($i + $k)))) }; $s } }
