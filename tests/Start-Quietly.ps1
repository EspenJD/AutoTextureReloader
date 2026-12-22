<#
Starts the isolated test game without showing, focusing or activating its
window, and returns the process. Start-Process has no such option.
#>
param(
    [Parameter(Mandatory)] [string]$Executable,
    [Parameter(Mandatory)] [string]$Arguments
)

if (-not ('Atr.QuietProcess' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

namespace Atr {
    public static class QuietProcess {
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct StartupInfo {
            public int cb; public string reserved, desktop, title;
            public int x, y, width, height, columns, rows, fill, flags;
            public short showWindow, reservedSize;
            public IntPtr reservedData, input, output, error;
        }
        [StructLayout(LayoutKind.Sequential)]
        struct ProcessInformation { public IntPtr process, thread; public int processId, threadId; }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool CreateProcessW(string application, StringBuilder command, IntPtr processSecurity,
            IntPtr threadSecurity, bool inherit, uint flags, IntPtr environment, string directory,
            ref StartupInfo startup, out ProcessInformation information);
        [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);

        public static int Start(string executable, string arguments, string directory) {
            const int UseShowWindow = 1; const short ShowNoActivate = 4; const uint Detached = 8;
            var startup = new StartupInfo { flags = UseShowWindow, showWindow = ShowNoActivate };
            startup.cb = Marshal.SizeOf(startup);
            ProcessInformation started;
            var command = new StringBuilder("\"" + executable + "\" " + arguments);
            if (!CreateProcessW(executable, command, IntPtr.Zero, IntPtr.Zero, false, Detached, IntPtr.Zero,
                    directory, ref startup, out started)) throw new Win32Exception();
            CloseHandle(started.thread);
            CloseHandle(started.process);
            return started.processId;
        }
    }
}
'@
}

$id = [Atr.QuietProcess]::Start($Executable, $Arguments, (Split-Path -Parent $Executable))
$process = Get-Process -Id $id
[void]$process.Handle # Keeps ExitCode readable after the game has closed.
$process
