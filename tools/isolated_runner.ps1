param(
    [Parameter(Mandatory)][string]$Evidence,
    [Parameter(Mandatory)][string]$Root,
    [int]$ExpectedStatus = 0,
    [string]$Program,
    [string]$Arguments = ''
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

public static class StageDeckUnitRunner
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct StartupInfo
    {
        public uint Size;
        public string Reserved, Desktop, Title;
        public uint X, Y, XSize, YSize, XCountChars, YCountChars, FillAttribute, Flags;
        public ushort ShowWindow, ReservedSize;
        public IntPtr ReservedBytes, StdInput, StdOutput, StdError;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ProcessInformation
    {
        public IntPtr Process, Thread;
        public uint ProcessId, ThreadId;
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr CreateDesktopW(string name, IntPtr device, IntPtr mode, uint flags,
        uint access, IntPtr security);
    [DllImport("user32.dll", SetLastError = true)]
    private static extern bool CloseDesktop(IntPtr desktop);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool CreateProcessW(string application, StringBuilder command,
        IntPtr processSecurity, IntPtr threadSecurity, bool inheritHandles, uint creationFlags,
        IntPtr environment, string directory, ref StartupInfo startup, out ProcessInformation created);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint WaitForSingleObject(IntPtr handle, uint milliseconds);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetExitCodeProcess(IntPtr process, out uint status);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool TerminateProcess(IntPtr process, uint status);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint SetErrorMode(uint mode);

    public static void Run(string root, string evidence, string only, string args, int expectedStatus)
    {
        var programs = new[] {
            "StageDeckUnitTests", "StageDeckPhase2LayoutTests",
            "StageDeckPhase2PixelUnitTests", "StageDeckPhase3UnitTests"
        };
        string name = "StageDeckUnit_" + Guid.NewGuid().ToString("N");
        IntPtr desktop = CreateDesktopW(name, IntPtr.Zero, IntPtr.Zero, 0, 0x10000000, IntPtr.Zero);
        if (desktop == IntPtr.Zero) throw new Win32Exception();
        Console.WriteLine("CreateDesktopW: " + name + " (no SwitchDesktop)");
        uint oldMode = SetErrorMode(0x0001 | 0x0002);
        try {
            foreach (string program in (String.IsNullOrEmpty(only) ? programs : new[] { only })) {
                string executable = Path.Combine(root, "build", "tests", program + ".exe");
                string log = Path.Combine(evidence, program + ".log");
                using (var input = new FileStream(Path.Combine(root, "CMakeLists.txt"), FileMode.Open, FileAccess.Read, FileShare.Inheritable))
                using (var output = new FileStream(log, FileMode.CreateNew, FileAccess.Write, FileShare.Inheritable)) {
                    var startup = new StartupInfo {
                        Size = (uint) Marshal.SizeOf<StartupInfo>(), Desktop = name, Flags = 0x100,
                        StdInput = input.SafeFileHandle.DangerousGetHandle(),
                        StdOutput = output.SafeFileHandle.DangerousGetHandle(),
                        StdError = output.SafeFileHandle.DangerousGetHandle()
                    };
                    var command = new StringBuilder("\"" + executable + "\"" + (String.IsNullOrEmpty(args) ? "" : " " + args));
                    Console.WriteLine(command);
                    ProcessInformation child;
                    if (!CreateProcessW(executable, command, IntPtr.Zero, IntPtr.Zero, true, 0x08000000,
                        IntPtr.Zero, root, ref startup, out child)) throw new Win32Exception();
                    try {
                        uint wait = WaitForSingleObject(child.Process, 120000);
                        if (wait == 258) {
                            if (!TerminateProcess(child.Process, 124)) throw new Win32Exception();
                            WaitForSingleObject(child.Process, 10000);
                            throw new TimeoutException(program);
                        }
                        if (wait != 0) throw new Win32Exception();
                        uint status;
                        if (!GetExitCodeProcess(child.Process, out status)) throw new Win32Exception();
                        Console.WriteLine("Exit code: " + status + ", output: " + Path.GetFileName(log));
                        if (status != expectedStatus) throw new InvalidOperationException(program + " exited " + status + ", expected " + expectedStatus);
                    } finally {
                        CloseHandle(child.Thread);
                        CloseHandle(child.Process);
                    }
                }
            }
        } finally {
            SetErrorMode(oldMode);
            if (!CloseDesktop(desktop)) throw new Win32Exception();
        }
    }
}
'@

[StageDeckUnitRunner]::Run($Root, $Evidence, $Program, $Arguments, $ExpectedStatus)
