param([string]$Out)
# read-only
Add-Type @"
using System;using System.Text;using System.Collections.Generic;using System.Runtime.InteropServices;
public static class W{
 public delegate bool EP(IntPtr h,IntPtr l);
 [DllImport("user32.dll")] public static extern bool EnumWindows(EP p,IntPtr l);
 [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
 [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
 [DllImport("user32.dll")] public static extern int GetWindowLong(IntPtr h,int i);
 [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h,out R r);
 [DllImport("user32.dll")] public static extern bool GetLayeredWindowAttributes(IntPtr h,out uint k,out byte a,out uint f);
 [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h,out uint p);
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h,StringBuilder s,int n);
 [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
 [StructLayout(LayoutKind.Sequential)] public struct R{public int l,t,r,b;}
 public static List<string> Snap(){var o=new List<string>();SetProcessDPIAware();
  EnumWindows((h,l)=>{ if(!IsWindowVisible(h))return true; uint p;GetWindowThreadProcessId(h,out p);var c=new StringBuilder(256);GetClassName(h,c,256);R r;GetWindowRect(h,out r);
   uint k,f=0;byte a=0;bool g=GetLayeredWindowAttributes(h,out k,out a,out f);
   o.Add(string.Format("{0:X8}|pid{1}|{2}|st{3:X8}|ex{4:X8}|{5},{6},{7},{8}|min{9}|lwa{10}:{11}:{12}",h.ToInt64(),p,c,GetWindowLong(h,-16),GetWindowLong(h,-20),r.l,r.t,r.r,r.b,IsIconic(h)?1:0,g?1:0,f,a));return true;},IntPtr.Zero);return o;}
}
"@
[W]::Snap() | Sort-Object | Out-File -Encoding utf8 $Out
"windows: $((Get-Content $Out).Count)"
