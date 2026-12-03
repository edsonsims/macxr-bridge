// SPDX-License-Identifier: MIT
// MacXR Bridge: what differs between the Mac and Windows Editors — where tools live (ffmpeg, adb), which video
// encoder to use, how to open a terminal and how to run a shell command.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using UnityEditor;

namespace MacXRBridge.EditorTools
{
    public static class BridgePlatform
    {
        public static bool IsWindows => MacXRBridge.BridgeNativeLib.IsWindows;
        public static bool IsMac => MacXRBridge.BridgeNativeLib.IsMac;
        public static string Name => IsWindows ? "Windows" : IsMac ? "macOS" : "Linux";

        static string Home => Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        static string LocalAppData => Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);

        /// <summary>First existing file among the candidates, then the same name on PATH; null when nowhere.</summary>
        public static string FindExecutable(string name, IEnumerable<string> candidates)
        {
            foreach (var c in candidates)
                if (!string.IsNullOrEmpty(c) && File.Exists(c)) return c;
            string file = IsWindows && !name.EndsWith(".exe", StringComparison.OrdinalIgnoreCase) ? name + ".exe" : name;
            foreach (var dir in (Environment.GetEnvironmentVariable("PATH") ?? "").Split(MacXRBridge.BridgeNativeLib.PathListSeparator))
            {
                if (string.IsNullOrWhiteSpace(dir)) continue;
                try
                {
                    string p = Path.Combine(dir.Trim().Trim('"'), file);
                    if (File.Exists(p)) return p;
                }
                catch (ArgumentException) { }
            }
            return null;
        }

        static string _ffmpeg;
        static double _ffmpegCheckedAt = -100;

        /// <summary>ffmpeg for recordings (null when missing). Looked up again at most every 10 s.</summary>
        public static string Ffmpeg
        {
            get
            {
                if (_ffmpeg != null && File.Exists(_ffmpeg)) return _ffmpeg;
                if (EditorApplication.timeSinceStartup - _ffmpegCheckedAt < 10) return _ffmpeg;
                _ffmpegCheckedAt = EditorApplication.timeSinceStartup;
                string custom = EditorPrefs.GetString("MacXRBridge.Ffmpeg", "");
                _ffmpeg = IsWindows
                    ? FindExecutable("ffmpeg", new[]
                    {
                        custom,
                        Path.Combine(LocalAppData, "Microsoft", "WinGet", "Links", "ffmpeg.exe"),
                        Path.Combine(Home, "scoop", "shims", "ffmpeg.exe"),
                        @"C:\ProgramData\chocolatey\bin\ffmpeg.exe",
                        @"C:\ffmpeg\bin\ffmpeg.exe",
                    })
                    : FindExecutable("ffmpeg", new[] { custom, "/opt/homebrew/bin/ffmpeg", "/usr/local/bin/ffmpeg", "/usr/bin/ffmpeg" });
                return _ffmpeg;
            }
        }

        public static string FfmpegInstallHint => IsWindows ? "winget install Gyan.FFmpeg (then restart Unity)" : "brew install ffmpeg";

        /// <summary>
        /// Video encoder arguments for recordings. macOS: the hardware encoder (VideoToolbox). Elsewhere: x264 on the CPU, which
        /// every ffmpeg build has; EditorPrefs "MacXRBridge.VideoEncoder" can name another (h264_nvenc, h264_qsv, h264_amf).
        /// </summary>
        public static string VideoEncoderArgs
        {
            get
            {
                string custom = EditorPrefs.GetString("MacXRBridge.VideoEncoder", "");
                if (!string.IsNullOrEmpty(custom)) return custom.StartsWith("-") ? custom : $"-c:v {custom} -b:v 16M";
                return IsMac ? "-c:v h264_videotoolbox -b:v 16M" : "-c:v libx264 -preset veryfast -crf 20";
            }
        }

        /// <summary>adb (Android platform-tools), for keeping the headset awake and for installing the Mac's Quest app.</summary>
        public static string Adb
        {
            get
            {
                string custom = EditorPrefs.GetString("MacXRBridge.Adb", "");
                return IsWindows
                    ? FindExecutable("adb", new[]
                    {
                        custom,
                        Path.Combine(LocalAppData, "Android", "Sdk", "platform-tools", "adb.exe"),
                        @"C:\Program Files\Meta Quest Developer Hub\resources\bin\adb.exe",
                        @"C:\Program Files\Oculus\Support\oculus-runtime\adb.exe",
                    })
                    : FindExecutable("adb", new[] { custom, "/opt/homebrew/bin/adb", Path.Combine(Home, "Library/Android/sdk/platform-tools/adb") });
            }
        }

        /// <summary>Opens a terminal window that runs the command and stays open (Terminal on the Mac, PowerShell on Windows).</summary>
        public static void OpenTerminal(string command)
        {
            if (IsWindows)
            {
                Process.Start(new ProcessStartInfo("powershell.exe", "-NoExit -NoProfile -ExecutionPolicy Bypass -Command \"" + command.Replace("\"", "\\\"") + "\"")
                {
                    UseShellExecute = true,
                });
                return;
            }
            string escaped = command.Replace("\\", "\\\\").Replace("\"", "\\\"");
            Process.Start("/usr/bin/osascript", $"-e \"tell application \\\"Terminal\\\" to activate\" -e \"tell application \\\"Terminal\\\" to do script \\\"{escaped}\\\"\"");
        }

        /// <summary>A repository script for this platform: scripts/name.sh on the Mac, scripts/windows/name.ps1 on Windows.</summary>
        public static string Script(string root, string macName, string windowsName)
        {
            return IsWindows ? Path.Combine(root, "scripts", "windows", windowsName) : Path.Combine(root, "scripts", macName);
        }

        /// <summary>The terminal command that runs a repository script (zsh on the Mac, PowerShell on Windows).</summary>
        public static string ScriptCommand(string scriptPath) =>
            IsWindows ? $"& '{scriptPath}'" : $"zsh '{scriptPath}'";

        /// <summary>Runs a script in the background, without a window (output goes nowhere).</summary>
        public static void RunScriptInBackground(string scriptPath)
        {
            var psi = IsWindows
                ? new ProcessStartInfo("powershell.exe", $"-NoProfile -ExecutionPolicy Bypass -File \"{scriptPath}\"")
                : new ProcessStartInfo("/bin/zsh", $"\"{scriptPath}\"");
            psi.UseShellExecute = false;
            psi.CreateNoWindow = true;
            Process.Start(psi);
        }

        /// <summary>
        /// A shell for the command bridge's "sh": a login zsh on the Mac (same PATH as Terminal), PowerShell on Windows.
        /// Writes the command to a script file next to the output and returns how to start it.
        /// </summary>
        public static ProcessStartInfo ShellScript(string folder, string id, string command, string outFile, out string script)
        {
            if (IsWindows)
            {
                script = Path.Combine(folder, "sh_" + id + ".ps1");
                File.WriteAllText(script, (outFile != null ? $"Start-Transcript -Path \"{outFile}\" | Out-Null\n" : "") + command + "\n" +
                                          (outFile != null ? "Stop-Transcript | Out-Null\n" : ""));
                return new ProcessStartInfo("powershell.exe", $"-NoProfile -ExecutionPolicy Bypass -File \"{script}\"");
            }
            script = Path.Combine(folder, "sh_" + id + ".zsh");
            File.WriteAllText(script, (outFile != null ? $"exec > \"{outFile}\" 2>&1\n" : "") + command + "\n");
            return new ProcessStartInfo("/bin/zsh", "-l \"" + script + "\"");
        }

#if UNITY_EDITOR_WIN
        [DllImport("advapi32", CharSet = CharSet.Unicode)]
        static extern int RegGetValueW(IntPtr hkey, string subKey, string value, uint flags, out uint type, StringBuilder data, ref uint size);
        static readonly IntPtr HKEY_LOCAL_MACHINE = new IntPtr(unchecked((int)0x80000002));
        const uint RRF_RT_REG_SZ = 0x2;
#endif

        /// <summary>
        /// The OpenXR runtime manifest a new instance would use: XR_RUNTIME_JSON when set, otherwise (Windows) the system's
        /// active runtime from the registry. Null when there is none.
        /// </summary>
        public static string ActiveOpenXRRuntime()
        {
            string env = Environment.GetEnvironmentVariable("XR_RUNTIME_JSON");
            if (!string.IsNullOrEmpty(env)) return env;
#if UNITY_EDITOR_WIN
            var data = new StringBuilder(1024);
            uint size = (uint)data.Capacity * 2;
            if (RegGetValueW(HKEY_LOCAL_MACHINE, @"SOFTWARE\Khronos\OpenXR\1", "ActiveRuntime", RRF_RT_REG_SZ, out _, data, ref size) == 0)
                return data.ToString();
#endif
            return null;
        }

        /// <summary>Reveals a folder in Finder / Explorer.</summary>
        public static void Reveal(string path) => EditorUtility.RevealInFinder(path);
    }
}
