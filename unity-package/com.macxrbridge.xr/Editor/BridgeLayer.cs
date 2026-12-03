// SPDX-License-Identifier: MIT
// MacXR Bridge: the OpenXR session layer (XR_APILAYER_MXB_session_tape) in this Editor.
//
// The layer sits between the app and whatever OpenXR runtime is active (Quest Link on Windows, the Meta XR Simulator,
// OXRSys on the Mac) and records or replays what the app asks about tracking and input: head and eyes, controllers,
// buttons and sticks, hand joints, pinches, microgestures, the interaction profile. Sessions use it on Windows, where
// the runtime itself cannot record; on the Mac they record it next to the runtime's own tape.
//
// How it gets in: before Play, XR_API_LAYER_PATH points to a manifest written to <project>/Library/MacXRBridge/OpenXRLayer
// (with the absolute path of the library in this package) and XR_ENABLE_API_LAYERS names the layer. The OpenXR loader
// reads both when Unity creates the OpenXR instance. The library is also loaded here, once, so the Editor talks to the
// same copy the loader uses (and it stays loaded between Plays).
//
// EditorPrefs "MacXRBridge.OpenXRLayer" turns it on or off (on by default when the library exists); changes apply at the
// next Play. Library: OpenXRLayer~/windows-x64 (in the repository) or OpenXRLayer~/macos (scripts/15-build-openxr-layer.sh).
using System;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using UnityEditor;
using UnityEngine;
using Native = MacXRBridge.BridgeNativeLib;

namespace MacXRBridge.EditorTools
{
    [InitializeOnLoad]
    public static class BridgeLayer
    {
        public const string LayerName = "XR_APILAYER_MXB_session_tape";
        public const string EnabledKey = "MacXRBridge.OpenXRLayer";
        /// <summary>The layer's tape inside a session folder.</summary>
        public const string TapeFile = "openxr.tape";

        delegate int IntFn();
        delegate int PathFn([MarshalAs(UnmanagedType.LPUTF8Str)] string path);
        delegate void ClockFn(double t, double speed);
        delegate void IntArgFn(int value);
        delegate void VoidFn();
        delegate double DoubleFn();
        delegate int StatusFn([Out] byte[] buffer, int size);

        static IntPtr _lib;
        static string _loadError = "";
        static IntFn _version, _instances, _recordStop, _state;
        static PathFn _recordStart, _replayStart;
        static ClockFn _replayClock;
        static IntArgFn _replayLoop;
        static VoidFn _replayStop;
        static DoubleFn _replayTime, _tapeDuration;
        static StatusFn _status;

        static BridgeLayer()
        {
            try { Apply(); }
            catch (Exception e) { Debug.LogWarning("[BridgeLayer] " + e.Message); }
        }

        // ---------------------------------------------------------------------------------------------------------
        // Where things are

        static string _packageFolder;

        static string PackageFolder
        {
            get
            {
                if (_packageFolder != null) return _packageFolder;
                _packageFolder = "";
                try
                {
                    var info = UnityEditor.PackageManager.PackageInfo.FindForAssembly(typeof(BridgeLayer).Assembly);
                    if (info != null && !string.IsNullOrEmpty(info.resolvedPath)) _packageFolder = Path.GetFullPath(info.resolvedPath);
                }
                catch { _packageFolder = ""; }
                return _packageFolder;
            }
        }

        static string PlatformFolder => BridgePlatform.IsWindows ? "windows-x64" : BridgePlatform.IsMac ? "macos" : "linux-x64";

        static string LibraryFileName => BridgePlatform.IsWindows ? "XrApiLayer_mxb_session_tape.dll"
            : BridgePlatform.IsMac ? "libXrApiLayer_mxb_session_tape.dylib" : "libXrApiLayer_mxb_session_tape.so";

        /// <summary>The layer library for this Editor, inside the package.</summary>
        public static string LibraryPath => Path.Combine(PackageFolder, "OpenXRLayer~", PlatformFolder, LibraryFileName);

        /// <summary>Folder the loader is pointed at (XR_API_LAYER_PATH): holds the generated manifest.</summary>
        public static string ManifestFolder => Path.Combine(Directory.GetCurrentDirectory(), "Library", "MacXRBridge", "OpenXRLayer");

        public static bool Available => PackageFolder != "" && File.Exists(LibraryPath);

        public static bool Enabled
        {
            get => EditorPrefs.GetBool(EnabledKey, true);
            set
            {
                EditorPrefs.SetBool(EnabledKey, value);
                Apply();
            }
        }

        // ---------------------------------------------------------------------------------------------------------
        // Turning it on

        /// <summary>Points the OpenXR loader at the layer (or away from it), for the next OpenXR instance.</summary>
        public static void Apply()
        {
            bool want = Enabled && Available;
            char sep = Native.PathListSeparator;
            string folder = ManifestFolder;
            var paths = (Environment.GetEnvironmentVariable("XR_API_LAYER_PATH") ?? "").Split(sep)
                .Where(p => p.Length > 0 && !SamePath(p, folder)).ToList();
            var layers = (Environment.GetEnvironmentVariable("XR_ENABLE_API_LAYERS") ?? "").Split(sep)
                .Where(l => l.Length > 0 && l != LayerName).ToList();
            if (want)
            {
                WriteManifest(folder);
                paths.Insert(0, folder);
                layers.Add(LayerName);
                Load();
                if (Elevated)
                    Debug.LogWarning("[BridgeLayer] Unity runs as administrator: the OpenXR loader ignores XR_API_LAYER_PATH in " +
                                     "elevated processes, so sessions won't record or replay through the layer. Restart Unity normally.");
            }
            Native.SetEnv("XR_API_LAYER_PATH", paths.Count > 0 ? string.Join(sep.ToString(), paths) : null);
            Native.SetEnv("XR_ENABLE_API_LAYERS", layers.Count > 0 ? string.Join(sep.ToString(), layers) : null);
        }

        [DllImport("shell32.dll")]
        static extern bool IsUserAnAdmin();

        static bool? _elevated;

        /// <summary>
        /// Windows: the Editor runs as administrator. The OpenXR loader ignores XR_API_LAYER_PATH (and XR_RUNTIME_JSON)
        /// in elevated processes, so the layer can't load there.
        /// </summary>
        public static bool Elevated
        {
            get
            {
                if (!BridgePlatform.IsWindows) return false;
                if (_elevated == null)
                {
                    try { _elevated = IsUserAnAdmin(); }
                    catch { _elevated = false; }
                }
                return _elevated.Value;
            }
        }

        static bool SamePath(string a, string b)
        {
            try { return string.Equals(Path.GetFullPath(a).TrimEnd('/', '\\'), Path.GetFullPath(b).TrimEnd('/', '\\'), StringComparison.OrdinalIgnoreCase); }
            catch { return false; }
        }

        static string JsonString(string s) => "\"" + s.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\"";

        static void WriteManifest(string folder)
        {
            Directory.CreateDirectory(folder);
            string json = "{\n" +
                          "    \"file_format_version\": \"1.0.0\",\n" +
                          "    \"api_layer\": {\n" +
                          $"        \"name\": \"{LayerName}\",\n" +
                          $"        \"library_path\": {JsonString(LibraryPath)},\n" +
                          "        \"api_version\": \"1.0\",\n" +
                          "        \"implementation_version\": \"1\",\n" +
                          "        \"description\": \"MacXR Bridge: records and replays a session's tracking and input on any OpenXR runtime\",\n" +
                          "        \"disable_environment\": \"DISABLE_XR_APILAYER_MXB_SESSION_TAPE\"\n" +
                          "    }\n" +
                          "}\n";
            string path = Path.Combine(folder, "XrApiLayer_mxb_session_tape.json");
            if (!File.Exists(path) || File.ReadAllText(path) != json) File.WriteAllText(path, json);
        }

        static bool Load()
        {
            if (_lib != IntPtr.Zero) return true;
            // Same absolute path as the manifest: the loader's LoadLibrary/dlopen returns this very module.
            _lib = Native.LoadLibrary(LibraryPath);
            if (_lib == IntPtr.Zero)
            {
                _loadError = Native.LastError();
                Debug.LogWarning($"[BridgeLayer] could not load {LibraryPath}: {_loadError}");
                return false;
            }
            _version = Fn<IntFn>("mxb_layer_version");
            _instances = Fn<IntFn>("mxb_layer_instances");
            _recordStart = Fn<PathFn>("mxb_layer_record_start");
            _recordStop = Fn<IntFn>("mxb_layer_record_stop");
            _replayStart = Fn<PathFn>("mxb_layer_replay_start");
            _replayClock = Fn<ClockFn>("mxb_layer_replay_clock");
            _replayLoop = Fn<IntArgFn>("mxb_layer_replay_loop");
            _replayStop = Fn<VoidFn>("mxb_layer_replay_stop");
            _state = Fn<IntFn>("mxb_layer_state");
            _replayTime = Fn<DoubleFn>("mxb_layer_replay_time");
            _tapeDuration = Fn<DoubleFn>("mxb_layer_tape_duration");
            _status = Fn<StatusFn>("mxb_layer_status");
            if (_version == null || _instances == null || _recordStart == null || _replayStart == null || _status == null)
            {
                _loadError = "the library has none of the layer's functions (an older build?)";
                _lib = IntPtr.Zero;
                return false;
            }
            return true;
        }

        static T Fn<T>(string name) where T : Delegate
        {
            IntPtr p = Native.Symbol(_lib, name);
            return p == IntPtr.Zero ? null : Marshal.GetDelegateForFunctionPointer<T>(p);
        }

        // ---------------------------------------------------------------------------------------------------------
        // Control

        /// <summary>The library is loaded in this Editor (its functions can be called).</summary>
        public static bool Loaded => _lib != IntPtr.Zero;

        /// <summary>An OpenXR instance runs through the layer right now (Play Mode with the layer enabled).</summary>
        public static bool Active => Loaded && _instances() > 0;

        public static bool IsRecording => Loaded && (_state() & 1) != 0;
        public static bool IsReplaying => Loaded && (_state() & 2) != 0;

        public static bool RecordStart(string path) => Active && _recordStart(path) == 1;
        public static int RecordStop() => Loaded ? _recordStop() : 0;
        /// <summary>Starts answering the app from the tape (clock at 0, speed 1). Returns the number of samples, 0 on failure.</summary>
        public static int ReplayStart(string path) => Loaded ? _replayStart(path) : 0;
        public static void ReplayClock(double t, double speed) { if (Loaded) _replayClock(t, speed); }
        public static void ReplayLoop(bool loop) { if (Loaded) _replayLoop?.Invoke(loop ? 1 : 0); }
        public static void ReplayStop() { if (Loaded) _replayStop(); }
        public static double ReplayTime => Loaded && _replayTime != null ? _replayTime() : 0;
        public static double TapeDuration => Loaded && _tapeDuration != null ? _tapeDuration() : 0;

        /// <summary>The layer's own status line (JSON), or why there is none.</summary>
        public static string StatusJson()
        {
            if (!Loaded) return "{}";
            var buffer = new byte[4096];
            int n = _status(buffer, buffer.Length);
            int len = Array.IndexOf(buffer, (byte)0);
            return Encoding.UTF8.GetString(buffer, 0, len < 0 ? Math.Min(n, buffer.Length) : len);
        }

        static string Field(string json, string name)
        {
            var m = Regex.Match(json, "\"" + name + "\":(\"((?:[^\"\\\\]|\\\\.)*)\"|[^,}]*)");
            if (!m.Success) return "";
            return m.Groups[2].Success && m.Groups[1].Value.StartsWith("\"") ? Regex.Unescape(m.Groups[2].Value) : m.Groups[1].Value;
        }

        /// <summary>One line for the panel and the Setup window.</summary>
        public static string Describe()
        {
            if (PackageFolder == "") return "OpenXR layer: the MacXR Bridge package folder was not found";
            if (!Available)
                return "OpenXR layer: not built for this Editor" + (BridgePlatform.IsMac ? " (zsh scripts/15-build-openxr-layer.sh)" : " (OpenXRLayer~/" + PlatformFolder + " is missing)");
            if (!Enabled) return "OpenXR layer: off";
            if (!Loaded) return "OpenXR layer: could not be loaded — " + _loadError;
            string json = StatusJson();
            if (!Active && Elevated)
                return "OpenXR layer: Unity runs as administrator, and the OpenXR loader ignores layers there — restart Unity normally";
            if (!Active) return EditorApplication.isPlaying
                ? "OpenXR layer: on, but this Play's OpenXR instance did not load it (turned on during Play? Stop and Play again)"
                : "OpenXR layer: on (loads with OpenXR when Play starts)";
            string state = IsRecording ? "recording" : IsReplaying ? $"replaying ({Field(json, "replayTime")} s)" : "idle";
            return $"OpenXR layer: active on \"{Field(json, "runtime")}\", {state}";
        }

        static string InProject(string p) => Path.IsPathRooted(p) ? p : Path.Combine(Directory.GetCurrentDirectory(), p);

        /// <summary>"layer" command: layer [on|off|status] | layer rec &lt;file&gt; | layer play &lt;file&gt; [loop] | layer clock &lt;t&gt; [speed] | layer stop.</summary>
        public static string Command(string arg)
        {
            string a = (arg ?? "").Trim();
            string verb = a.Split(' ')[0];
            string rest = a.Length > verb.Length ? a.Substring(verb.Length).Trim() : "";
            switch (verb)
            {
                case "on":
                    Enabled = true;
                    return Describe() + (EditorApplication.isPlaying && !Active ? "" : "\n(applies to the next Play)");
                case "off":
                    Enabled = false;
                    return "OpenXR layer: off from the next Play";
                case "rec":
                case "record":
                    if (rest == "") rest = "Sessions/layer-" + DateTime.Now.ToString("yyyyMMdd-HHmmss") + ".tape";
                    Directory.CreateDirectory(Path.GetDirectoryName(InProject(rest)) ?? ".");
                    return RecordStart(InProject(rest)) ? "layer recording → " + InProject(rest) : "could not record: " + Describe() + " " + Field(StatusJson(), "message");
                case "play":
                case "replay":
                {
                    bool loop = rest.EndsWith(" loop");
                    string file = loop ? rest.Substring(0, rest.Length - 5).Trim() : rest;
                    int n = ReplayStart(InProject(file));
                    if (n <= 0) return "could not replay: " + Field(StatusJson(), "message");
                    ReplayLoop(loop);
                    return $"layer replaying {n} samples ({TapeDuration:F1} s){(loop ? ", looping" : "")}";
                }
                case "clock":
                {
                    // layer clock <t> [speed]: moves the replay to tape time t (speed 0 = paused, default).
                    var parts = rest.Split(new[] { ' ' }, StringSplitOptions.RemoveEmptyEntries);
                    var inv = System.Globalization.CultureInfo.InvariantCulture;
                    if (parts.Length == 0 || !double.TryParse(parts[0], System.Globalization.NumberStyles.Float, inv, out double t))
                        return "usage: layer clock <seconds> [speed]";
                    double speed = 0;
                    if (parts.Length > 1) double.TryParse(parts[1], System.Globalization.NumberStyles.Float, inv, out speed);
                    ReplayClock(t, speed);
                    return IsReplaying ? $"layer replay at {t:F2} s, speed {speed:F2}" : "no layer replay running";
                }
                case "stop":
                {
                    int samples = IsRecording ? RecordStop() : 0;
                    bool wasReplaying = IsReplaying;
                    ReplayStop();
                    return (samples > 0 ? $"recorded {samples} samples. " : "") + (wasReplaying ? "replay stopped. " : "") + Describe();
                }
                default:
                    return Describe() + "\n" + StatusJson();
            }
        }
    }
}
