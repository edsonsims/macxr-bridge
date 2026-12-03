// SPDX-License-Identifier: MIT
// MacXR Bridge: the Quest passthrough camera frames, for sessions, recordings, the spectator and the debug view.
//   Mac (OXRSys runtime): the runtime relays the frames; we grab its C functions (oxrsys_camera_*) and copy the RGBA
//                          into a Texture2D.
//   Any other runtime (Quest Link on Windows, the XR Simulator): MRUK's PassthroughCameraAccess already receives the
//                          frames in the Editor; we read its texture, intrinsics and camera pose.
//   Session replay: the recorded frame (BridgeSession), whatever the runtime.

using System;
using System.IO;
using System.Runtime.InteropServices;
using Meta.XR;
using Unity.Collections;
using UnityEngine;

namespace MacXRBridge.EditorTools
{
    public static class BridgeCameraSource
    {
        [StructLayout(LayoutKind.Sequential)]
        public struct FrameInfo
        {
            public uint width, height, valid, frameId;
            public float fx, fy, cx, cy;   // intrinsics in frame pixels (principal point from the bottom-left)
            public float qx, qy, qz, qw;   // cameraPose.orientation
            public float px, py, pz;       // cameraPose.position
            public long captureTimeNs;
        }

        delegate int ConnectedDelegate();
        delegate int GetLatestDelegate(IntPtr dst, uint dstCapacity, uint lastFrameId, out FrameInfo info);

        static ConnectedDelegate _connected;
        static GetLatestDelegate _getLatest;
        static bool _resolved;

        static Texture2D _texture;
        static FrameInfo _lastInfo;

        /// <summary>Each new frame: RGBA with row 0 at the bottom (like the texture). The buffer is reused: copy it.</summary>
        public static event Action<byte[], FrameInfo> FrameLoaded;

        /// <summary>After a replay (BridgeSession): starts pulling from the live camera again from scratch.</summary>
        public static void ResetAfterReplay()
        {
            _texture = null;
            _lastFrameId = 0;
            _lastInfo = default;
            _lastPcaStamp = 0;
        }

        /// <summary>Latest frame already loaded (pulls a newer one if available), without competing with the feed.</summary>
        public static bool TryGetLatestTexture(out Texture2D texture, out FrameInfo info)
        {
            TryGetFrame(out _, out _);
            texture = _texture;
            info = _lastInfo;
            return texture != null && info.frameId != 0;
        }
        static uint _lastFrameId;
        static byte[] _buffer;
        static byte[] _flipped;

        /// <summary>Where live frames come from: the OXRSys runtime's relay, or MRUK's PassthroughCameraAccess.</summary>
        public static bool FromRuntime
        {
            get
            {
                double now = UnityEditor.EditorApplication.timeSinceStartup;
                if (now - _fromRuntimeAt > 1.0 || now < _fromRuntimeAt)
                {
                    _fromRuntime = MacXRBridge.BridgeRuntime.IsMacXRBridge();
                    _fromRuntimeAt = now;
                }
                return _fromRuntime;
            }
        }
        static bool _fromRuntime;
        static double _fromRuntimeAt = -10;

        static bool Resolve()
        {
            if (_resolved) return true; // only cache success: outside Play the runtime isn't loaded
            // The runtime is already loaded in the process (active OpenXR runtime) and exports the symbols with default
            // visibility: this finds the LIVE instance without loading a 2nd copy (which would have no frames).
            IntPtr pc = MacXRBridge.BridgeNativeLib.RuntimeSymbol("oxrsys_camera_connected");
            IntPtr pg = MacXRBridge.BridgeNativeLib.RuntimeSymbol("oxrsys_camera_get_latest");
            if (pc == IntPtr.Zero || pg == IntPtr.Zero) return false; // runtime not loaded yet (outside Play) or not OXRSys
            _connected = Marshal.GetDelegateForFunctionPointer<ConnectedDelegate>(pc);
            _getLatest = Marshal.GetDelegateForFunctionPointer<GetLatestDelegate>(pg);
            _resolved = true;
            return true;
        }

        public static bool IsConnected()
        {
            if (BridgeSession.Replaying) return true;
            if (FromRuntime) return Resolve() && _connected() != 0;
            var pca = Pca();
            return pca != null && pca.isActiveAndEnabled && pca.IsPlaying;
        }

        /// <summary>Pulls the most recent frame (if newer). Updates the Texture2D and returns the FrameInfo.</summary>
        public static bool TryGetFrame(out Texture2D texture, out FrameInfo info)
        {
            texture = _texture;
            info = default;
            if (BridgeSession.Replaying)
            {
                // Recorded session in place of the real camera (the headset may not even be on).
                info = BridgeSession.ReplayInfo;
                var replay = BridgeSession.ReplayTexture;
                if (replay == null || info.frameId == 0 || info.frameId == _lastFrameId) return false;
                _lastFrameId = info.frameId;
                _lastInfo = info;
                _texture = replay;
                texture = replay;
                return true;
            }
            if (!FromRuntime) return TryGetPcaFrame(out texture, out info);
            if (!Resolve()) return false;

            // First pass: get the dimensions without copying (capacity 0).
            FrameInfo probe;
            _getLatest(IntPtr.Zero, 0, _lastFrameId, out probe);
            if (probe.valid == 0 || probe.width == 0 || probe.height == 0) { info = probe; return false; }

            int need = (int)(probe.width * probe.height * 4);
            if (_buffer == null || _buffer.Length < need) _buffer = new byte[need];
            if (_texture == null || _texture.width != probe.width || _texture.height != probe.height)
            {
                _texture = new Texture2D((int)probe.width, (int)probe.height, TextureFormat.RGBA32, false);
            }

            GCHandle h = GCHandle.Alloc(_buffer, GCHandleType.Pinned);
            try
            {
                int ok = _getLatest(h.AddrOfPinnedObject(), (uint)need, _lastFrameId, out info);
                if (ok == 0 || info.valid == 0) return false;
            }
            finally { h.Free(); }

            _lastFrameId = info.frameId;
            _lastInfo = info;
            // The runtime delivers RGBA top to bottom (CoreGraphics); Unity's Texture2D has row 0 at the BOTTOM.
            // Without flipping the rows, the image was upside down on the quad, in YOLO and in the ray projection
            // (it looked "upside down and mirrored"; alignment with depth confirmed it: a vertical flip).
            int row = (int)info.width * 4, rows = (int)info.height;
            if (_flipped == null || _flipped.Length < need) _flipped = new byte[need];
            for (int y = 0; y < rows; y++) Buffer.BlockCopy(_buffer, y * row, _flipped, (rows - 1 - y) * row, row);
            _texture.LoadRawTextureData(_flipped);
            _texture.Apply(false);
            texture = _texture;
            FrameLoaded?.Invoke(_flipped, info);
            return true;
        }

        // ------------------------------------------------------------------------------------------------------------
        // PassthroughCameraAccess (Quest Link, XR Simulator)

        static PassthroughCameraAccess _pca;
        static long _lastPcaStamp;
        static uint _pcaFrames;
        static byte[] _pcaBytes;
        static Texture2D _readback;

        static PassthroughCameraAccess Pca()
        {
            if (_pca != null) return _pca;
            _pca = UnityEngine.Object.FindAnyObjectByType<PassthroughCameraAccess>();
            return _pca;
        }

        /// <summary>Bottom-first RGBA of a texture (CPU-side RGBA32 as is, anything else read back from the GPU).</summary>
        static byte[] ReadBottomFirst(Texture tex, int w, int h, out Texture2D readable)
        {
            int need = w * h * 4;
            if (tex is Texture2D t2 && t2.format == TextureFormat.RGBA32 && t2.isReadable && t2.width == w && t2.height == h)
            {
                readable = t2;
                NativeArray<byte> raw = t2.GetRawTextureData<byte>();
                if (raw.Length < need) return null;
                if (_pcaBytes == null || _pcaBytes.Length != need) _pcaBytes = new byte[need];
                NativeArray<byte>.Copy(raw, _pcaBytes, need);
                return _pcaBytes;
            }
            var rt = RenderTexture.GetTemporary(w, h, 0, RenderTextureFormat.ARGB32);
            Graphics.Blit(tex, rt);
            var previous = RenderTexture.active;
            RenderTexture.active = rt;
            if (_readback == null || _readback.width != w || _readback.height != h)
                _readback = new Texture2D(w, h, TextureFormat.RGBA32, false) { name = "MacXR Camera Readback" };
            _readback.ReadPixels(new Rect(0, 0, w, h), 0, 0, false);
            _readback.Apply(false);
            RenderTexture.active = previous;
            RenderTexture.ReleaseTemporary(rt);
            readable = _readback;
            return _readback.GetRawTextureData();
        }

        static bool TryGetPcaFrame(out Texture2D texture, out FrameInfo info)
        {
            texture = _texture;
            info = default;
            var pca = Pca();
            if (pca == null || !pca.isActiveAndEnabled || !pca.IsPlaying) return false;
            long stamp = pca.Timestamp.Ticks;
            if (stamp == 0 || stamp == _lastPcaStamp) return false; // no new frame since the last call
            var tex = pca.GetTexture();
            if (tex == null) return false;
            _lastPcaStamp = stamp;

            Vector2Int res = pca.CurrentResolution;
            int w = res.x > 0 ? res.x : tex.width, h = res.y > 0 ? res.y : tex.height;
            byte[] bytes = null;
            if (tex is Texture2D t2 && t2.format == TextureFormat.RGBA32 && t2.isReadable && t2.width == w && t2.height == h && FrameLoaded == null)
                _texture = t2; // nobody needs the bytes: the PassthroughCameraAccess texture is enough
            else
            {
                bytes = ReadBottomFirst(tex, w, h, out var readable);
                if (bytes == null) return false;
                _texture = readable;
            }

            // Intrinsics in frame pixels: MRUK gives them for the sensor and crops the sensor to the frame's aspect.
            var k = pca.Intrinsics;
            Vector2 sensor = k.SensorResolution.x > 0 && k.SensorResolution.y > 0 ? (Vector2)k.SensorResolution : new Vector2(w, h);
            Vector2 scale = new Vector2(w, h) / sensor;
            scale /= Mathf.Max(scale.x, scale.y);
            float cropX = sensor.x * (1f - scale.x) * 0.5f, cropY = sensor.y * (1f - scale.y) * 0.5f;
            float cropW = sensor.x * scale.x, cropH = sensor.y * scale.y;
            Pose pose = pca.GetCameraPose();
            info = new FrameInfo
            {
                width = (uint)w, height = (uint)h, valid = 1, frameId = ++_pcaFrames,
                fx = k.FocalLength.x * w / cropW, fy = k.FocalLength.y * h / cropH,
                cx = (k.PrincipalPoint.x - cropX) * w / cropW, cy = (k.PrincipalPoint.y - cropY) * h / cropH,
                qx = pose.rotation.x, qy = pose.rotation.y, qz = pose.rotation.z, qw = pose.rotation.w,
                px = pose.position.x, py = pose.position.y, pz = pose.position.z,
                captureTimeNs = (stamp - DateTime.UnixEpoch.Ticks) * 100,
            };
            _lastInfo = info;
            texture = _texture;
            if (bytes != null) FrameLoaded?.Invoke(bytes, info);
            return true;
        }

        /// <summary>Saves the current frame as a PNG (for inspection) and returns a summary.</summary>
        public static string Capture(string path)
        {
            if (!IsConnected()) return FromRuntime ? "camera not connected (camera channel 9949)" : "no PassthroughCameraAccess playing in the scene";
            if (!TryGetFrame(out var tex, out var info) && !(!FromRuntime && TryGetLatestTexture(out tex, out info)))
                return $"no new frame (valid={info.valid} {info.width}x{info.height} frameId={info.frameId})";
            if (string.IsNullOrEmpty(path)) path = Path.Combine(Directory.GetCurrentDirectory(), ".macxr", "camera.png");
            Directory.CreateDirectory(Path.GetDirectoryName(path));
            // EncodeToPNG writes texture row 0 at the top of the PNG: we encode a top-to-bottom copy.
            byte[] topFirst = _buffer;
            if (!FromRuntime || BridgeSession.Replaying)
            {
                byte[] bottomFirst = ReadBottomFirst(tex, tex.width, tex.height, out _);
                int row = tex.width * 4, rows = tex.height;
                topFirst = new byte[row * rows];
                for (int y = 0; y < rows; y++) Buffer.BlockCopy(bottomFirst, y * row, topFirst, (rows - 1 - y) * row, row);
            }
            var top = new Texture2D(tex.width, tex.height, TextureFormat.RGBA32, false);
            top.LoadRawTextureData(topFirst);
            top.Apply(false);
            File.WriteAllBytes(path, top.EncodeToPNG());
            UnityEngine.Object.DestroyImmediate(top);
            return $"frame {info.width}x{info.height} frameId={info.frameId} fx={info.fx:F1} fy={info.fy:F1} " +
                   $"camPos=({info.px:F2},{info.py:F2},{info.pz:F2}) → {path}";
        }
    }
}
