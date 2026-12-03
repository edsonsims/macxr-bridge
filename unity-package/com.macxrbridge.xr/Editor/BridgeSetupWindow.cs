// SPDX-License-Identifier: MIT
// MacXR Bridge: setup and diagnostics (Window > MacXR Bridge > Setup & Diagnostics).
// Checks each piece and offers the button that fixes it.
//   Mac: compiled runtime, this Unity using the runtime (without having to launch Unity from a script), project XR, app
//        on the Quest, Quest microphone, the OpenXR session layer, ffmpeg. "Install everything" runs scripts/install.sh.
//   Windows: the active OpenXR runtime (Quest Link), the OpenXR session layer, project XR, the Quest on adb (optional),
//        ffmpeg. "Install everything" runs scripts/windows/setup.ps1.
using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;
using UnityEditor;
using UnityEditor.XR.Management;
using UnityEngine;
using UnityEngine.XR.Management;
using UnityEngine.XR.OpenXR;

namespace MacXRBridge.EditorTools
{
    // This Unity uses the MacXR Bridge runtime without being launched from a script: XR_RUNTIME_JSON is set in the process before Play.
    // (Separate class: an EditorWindow's static constructor runs during deserialization, where EditorPrefs is not allowed.)
    // Mac only: on Windows the active runtime is the system's (Quest Link sets it).
    [InitializeOnLoad]
    static class BridgeRuntimeEnv
    {
        public const string AutoEnvKey = "MacXRBridge.AutoRuntimeEnv";

        static BridgeRuntimeEnv()
        {
            if (!BridgePlatform.IsMac) return;
            EditorApplication.delayCall += () =>
            {
                if (!EditorPrefs.GetBool(AutoEnvKey, true)) return;
                string current = Environment.GetEnvironmentVariable("XR_RUNTIME_JSON");
                if (string.IsNullOrEmpty(current) && File.Exists(BridgeSetupWindow.RuntimeJson)) Use();
            };
        }

        public static void Use()
        {
            MacXRBridge.BridgeNativeLib.SetEnv("XR_RUNTIME_JSON", BridgeSetupWindow.RuntimeJson);
            UnityEngine.Debug.Log("[MacXRBridge] this Unity uses the MacXR Bridge runtime: " + BridgeSetupWindow.RuntimeJson);
        }
    }

    public class BridgeSetupWindow : EditorWindow
    {
        [MenuItem("Window/MacXR Bridge/Setup & Diagnostics", priority = 1)]
        public static void Open() => GetWindow<BridgeSetupWindow>("MacXR Setup");

        static string Root => BridgePanel.BridgeRoot;
        public static string RuntimeJson => Path.Combine(Root, "oxrsys", "build", "macos-arm64", "runtime", "oxrsys-runtime.json");
        static string RuntimeDylib => Path.Combine(Root, "oxrsys", "build", "macos-arm64", "runtime", "liboxrsys-runtime.dylib");
        static string Apk => Path.Combine(Root, "oxrsys", "clients", "android-vr", "app", "build", "outputs", "apk", "release", "app-release.apk");

        static string _adbState = "(checking…)", _adbAction = "";
        static bool _adbBusy;
        static double _nextAdbCheck;

        // adb always runs off the main thread (never blocks the Editor).
        static void RunAdb(string args, Action<string> done)
        {
            string adb = BridgePlatform.Adb;
            if (adb == null) { done("adb not found (install the Android SDK platform-tools)"); return; }
            _adbBusy = true;
            new Thread(() =>
            {
                string output;
                try
                {
                    // Start the adb server first WITHOUT redirected output: a server started by a redirected command inherits
                    // the pipes, so reading the output never ends and the check stayed at "(checking…)" forever.
                    var server = Process.Start(new ProcessStartInfo(adb, "start-server") { UseShellExecute = false, CreateNoWindow = true });
                    server.WaitForExit(20000);
                    var p = Process.Start(new ProcessStartInfo(adb, args) { UseShellExecute = false, RedirectStandardOutput = true, RedirectStandardError = true, CreateNoWindow = true });
                    var stdout = p.StandardOutput.ReadToEndAsync();
                    var stderr = p.StandardError.ReadToEndAsync();
                    bool exited = p.WaitForExit(120000);
                    if (!exited) { try { p.Kill(); } catch { } }
                    output = (stdout.Wait(2000) ? stdout.Result : "") + (stderr.Wait(2000) ? stderr.Result : "") + (exited ? "" : " (timed out)");
                }
                catch (Exception e) { output = e.Message; }
                _adbBusy = false;
                EditorApplication.delayCall += () => { done(output.Trim()); RepaintOpen(); };
            }) { IsBackground = true }.Start();
        }

        static void RepaintOpen()
        {
            foreach (var w in Resources.FindObjectsOfTypeAll<BridgeSetupWindow>()) w.Repaint();
        }

        static void CheckQuest()
        {
            if (_adbBusy) return;
            RunAdb("devices", devices =>
            {
                var line = devices.Split('\n').Skip(1).FirstOrDefault(l => l.Trim().Length > 0);
                if (line == null) { _adbState = "no Quest connected by cable"; return; }
                if (line.Contains("unauthorized")) { _adbState = "Quest connected by cable, but USB debugging was not accepted (accept it on the headset with \"Always allow\")"; return; }
                if (BridgePlatform.IsWindows) { _adbState = "Quest connected by cable (adb)"; return; }
                RunAdb("shell pm list packages net.demonixis.oxrsys.android", pkg =>
                    _adbState = pkg.Contains("net.demonixis.oxrsys.android") ? "Quest connected by cable, OXRSys app installed" : "Quest connected by cable, OXRSys app NOT installed");
            });
        }

        static void Terminal(string command) => BridgePlatform.OpenTerminal(command);

        static bool XrConfigured(out string detail)
        {
            detail = "";
            if (!EditorBuildSettings.TryGetConfigObject(XRGeneralSettings.k_SettingsKey, out XRGeneralSettingsPerBuildTarget per) || per == null) { detail = "XR Plug-in Management is not configured"; return false; }
            var gs = per.SettingsForBuildTarget(BuildTargetGroup.Standalone);
            bool ok = gs != null && gs.Manager != null && gs.Manager.activeLoaders.Any(l => l is OpenXRLoader);
            detail = ok ? $"OpenXR active on {BridgePlatform.Name} (Standalone)" : $"OpenXR is not active on {BridgePlatform.Name} (Standalone)";
            return ok;
        }

        Vector2 _scroll;

        void OnEnable()
        {
            titleContent = new GUIContent("MacXR Setup"); // windows restored from an older layout keep their old title otherwise
            minSize = new Vector2(360, 380);
            _nextAdbCheck = 0;
        }

        static string Home => Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        static string Short(string path) => !string.IsNullOrEmpty(Home) && path.StartsWith(Home) ? "~" + path.Substring(Home.Length) : path;
        static GUIStyle _rowStyle;
        static GUIStyle RowStyle => _rowStyle ??= new GUIStyle(EditorStyles.label) { richText = true, wordWrap = true };

        void Update()
        {
            if (EditorApplication.timeSinceStartup < _nextAdbCheck) return;
            _nextAdbCheck = EditorApplication.timeSinceStartup + 5;
            CheckQuest();
            Repaint();
        }

        static void Row(bool ok, string title, string detail, string button = null, Action action = null)
        {
            using (new EditorGUILayout.HorizontalScope())
            {
                GUILayout.Label(ok ? "<color=#3c3>✔</color>" : "<color=#e44>✖</color>", RowStyle, GUILayout.Width(18));
                GUILayout.Label($"<b>{title}</b> — {detail}", RowStyle);
                if (button != null && GUILayout.Button(button, GUILayout.Width(150))) action?.Invoke();
            }
        }

        static void LayerRow()
        {
            string text = BridgeLayer.Describe();
            bool ok = BridgeLayer.Available && BridgeLayer.Enabled && BridgeLayer.Loaded;
            string detail = text.StartsWith("OpenXR layer: ") ? text.Substring("OpenXR layer: ".Length) : text;
            detail += " — records and replays sessions' tracking on any OpenXR runtime";
            if (!BridgeLayer.Available && BridgePlatform.IsMac)
                Row(false, "OpenXR session layer", detail, "Build (Terminal)", () => Terminal(BridgePlatform.ScriptCommand(Path.Combine(Root, "scripts", "15-build-openxr-layer.sh"))));
            else if (BridgeLayer.Available)
                Row(ok, "OpenXR session layer", detail, BridgeLayer.Enabled ? "Turn off" : "Turn on", () => BridgeLayer.Enabled = !BridgeLayer.Enabled);
            else
                Row(false, "OpenXR session layer", detail);
        }

        static void FfmpegRow()
        {
            bool ffmpeg = BridgePlatform.Ffmpeg != null;
            Row(ffmpeg, "ffmpeg", ffmpeg ? "present (recordings): " + Short(BridgePlatform.Ffmpeg) : "missing — video recording will not work",
                ffmpeg ? null : BridgePlatform.IsWindows ? "winget install" : "brew install ffmpeg",
                () => Terminal(BridgePlatform.IsWindows ? "winget install --id Gyan.FFmpeg -e" : "brew install ffmpeg"));
        }

        void OnGUI()
        {
            _scroll = EditorGUILayout.BeginScrollView(_scroll, false, false, GUIStyle.none, GUI.skin.verticalScrollbar, GUIStyle.none);
            EditorGUILayout.LabelField("MacXR Bridge — setup and diagnostics", EditorStyles.boldLabel);
            EditorGUILayout.HelpBox(BridgePlatform.IsWindows
                ? "On Windows, Quest Link runs Play Mode on the headset; MacXR Bridge adds session record and replay (OpenXR layer), " +
                  "perception tests, mixed reality recording, the spectator and the command bridge."
                : "Unity Play Mode on Quest 3 from the Mac (like Quest Link on Windows), with camera, depth, room, " +
                  "audio, microphone, microgestures, recording, sessions and spectator view.", MessageType.None);
            using (new EditorGUILayout.HorizontalScope())
            {
                EditorGUILayout.LabelField("Folder", GUILayout.Width(50));
                EditorGUILayout.SelectableLabel(Short(Root), GUILayout.Height(18));
                if (GUILayout.Button("Choose…", GUILayout.Width(90)))
                {
                    string p = EditorUtility.OpenFolderPanel("macxr-bridge folder", Root, "");
                    if (!string.IsNullOrEmpty(p)) BridgePanel.BridgeRoot = p;
                }
            }
            string installScript = BridgePlatform.Script(Root, "install.sh", "setup.ps1");
            if (GUILayout.Button(BridgePlatform.IsWindows ? "Check and set up (PowerShell: scripts/windows/setup.ps1)" : "Install everything (Terminal: scripts/install.sh)", GUILayout.Height(28)))
                Terminal(BridgePlatform.ScriptCommand(installScript));
            EditorGUILayout.Space();

            Row(Directory.Exists(Path.Combine(Root, "scripts")), "Folder", Directory.Exists(Path.Combine(Root, "scripts")) ? "found" : "not found — choose the macxr-bridge folder");
            if (BridgePlatform.IsWindows) OnGUIWindows();
            else OnGUIMac();
            FfmpegRow();
            EditorGUILayout.Space();
            if (GUILayout.Button("Open the MacXR Bridge panel")) BridgePanel.Open();
            EditorGUILayout.EndScrollView();
        }

        static void OnGUIMac()
        {
            bool runtime = File.Exists(RuntimeDylib) && File.Exists(RuntimeJson);
            Row(runtime, "Mac OpenXR runtime", runtime ? "built" : "not built", runtime ? "Rebuild (Terminal)" : "Build (Terminal)",
                () => Terminal(BridgePlatform.ScriptCommand(Path.Combine(Root, "scripts", "10-build-runtime.sh"))));
            string env = Environment.GetEnvironmentVariable("XR_RUNTIME_JSON") ?? "";
            bool usesRuntime = env == RuntimeJson || (env.Contains("oxrsys") && File.Exists(env));
            Row(usesRuntime, "This Unity uses the runtime", usesRuntime ? "yes (XR_RUNTIME_JSON)" : "XR_RUNTIME_JSON does not point to MacXR Bridge",
                usesRuntime ? null : "Use in this Unity", () => { BridgeRuntimeEnv.Use(); EditorPrefs.SetBool(BridgeRuntimeEnv.AutoEnvKey, true); });
            bool xr = XrConfigured(out var xrDetail);
            Row(xr, "Project", xrDetail, xr ? null : "Configure XR", () => UnityEngine.Debug.Log("[BridgeSetup] " + CommandBridge.ConfigureStandaloneXR()));
            bool apk = File.Exists(Apk);
            Row(_adbState.Contains("app installed"), "Quest", _adbState + (_adbAction != "" ? " · " + _adbAction : ""),
                !apk ? "Build app (Terminal)" : _adbState.Contains("app installed") ? "Reinstall app" : "Install app", () =>
                {
                    if (!apk) { Terminal(BridgePlatform.ScriptCommand(Path.Combine(Root, "scripts", "30-build-quest-client.sh"))); return; }
                    _adbAction = "installing…";
                    RunAdb($"install -r \"{Apk}\"", r => { _adbAction = r.Contains("Success") ? "app installed" : r; RunAdb("shell pm grant net.demonixis.oxrsys.android android.permission.RECORD_AUDIO", _ => { }); CheckQuest(); });
                });
            bool mic = Microphone.devices.Contains(BridgeMic.DeviceName);
            Row(mic, "Headset microphone", mic ? "\"" + BridgeMic.DeviceName + "\" installed" : "audio device not installed", mic ? "Reinstall (password)" : "Install (password)",
                () => Terminal(BridgePlatform.ScriptCommand(Path.Combine(Root, "scripts", "65-install-mic-driver.sh"))));
            LayerRow();
        }

        static void OnGUIWindows()
        {
            string json = BridgePlatform.ActiveOpenXRRuntime();
            string name = EditorApplication.isPlaying ? SafeRuntimeName() : null;
            bool link = (json ?? "").IndexOf("oculus", StringComparison.OrdinalIgnoreCase) >= 0 || (json ?? "").IndexOf("meta", StringComparison.OrdinalIgnoreCase) >= 0;
            Row(json != null, "OpenXR runtime",
                json == null ? "none is active (open Meta Horizon Link and set it as the OpenXR runtime)"
                    : (name != null ? $"\"{name}\" — " : "") + Short(json) + (link ? "" : " (not Meta Horizon Link: hands, passthrough and the camera need Link)"));
            LayerRow();
            bool xr = XrConfigured(out var xrDetail);
            Row(xr, "Project", xrDetail, xr ? null : "Configure XR", () => UnityEngine.Debug.Log("[BridgeSetup] " + CommandBridge.ConfigureStandaloneXR()));
            Row(_adbState.Contains("connected by cable (adb)"), "Quest on adb (optional)",
                _adbState + " — only to keep the headset awake during unattended replays");
        }

        static string SafeRuntimeName()
        {
            try { return OpenXRRuntime.name; } catch { return null; }
        }
    }
}
