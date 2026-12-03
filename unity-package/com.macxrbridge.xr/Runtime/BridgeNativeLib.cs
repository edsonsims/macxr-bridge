// SPDX-License-Identifier: MIT
// MacXR Bridge: native libraries and the process environment, on each Editor platform.
//   macOS:   dlopen/dlsym from libSystem, setenv (the OpenXR loader reads the C environment, not .NET's copy).
//   Windows: GetModuleHandle/LoadLibrary/GetProcAddress, SetEnvironmentVariable (what the loader reads).
//   Linux:   libdl and libc.
// RuntimeSymbol finds the C functions of the OXRSys runtime (macOS only): on any other runtime it returns zero and
// every feature that needs it turns itself off.
#if UNITY_EDITOR
using System;
using System.IO;
using System.Runtime.InteropServices;

namespace MacXRBridge
{
    public static class BridgeNativeLib
    {
#if UNITY_EDITOR_OSX
        const string LibSystem = "/usr/lib/libSystem.B.dylib";
        [DllImport(LibSystem)] static extern IntPtr dlopen(string path, int mode);
        [DllImport(LibSystem)] static extern IntPtr dlsym(IntPtr handle, string symbol);
        [DllImport(LibSystem)] static extern IntPtr dlerror();
        [DllImport(LibSystem)] static extern int setenv(string name, string value, int overwrite);
        [DllImport(LibSystem)] static extern int unsetenv(string name);
        const int RTLD_NOW = 0x2, RTLD_LOCAL = 0x4, RTLD_NOLOAD = 0x10;
        static readonly IntPtr RTLD_DEFAULT = new IntPtr(-2);
#elif UNITY_EDITOR_LINUX
        [DllImport("libdl.so.2")] static extern IntPtr dlopen(string path, int mode);
        [DllImport("libdl.so.2")] static extern IntPtr dlsym(IntPtr handle, string symbol);
        [DllImport("libdl.so.2")] static extern IntPtr dlerror();
        [DllImport("libc")] static extern int setenv(string name, string value, int overwrite);
        [DllImport("libc")] static extern int unsetenv(string name);
        const int RTLD_NOW = 0x2, RTLD_LOCAL = 0x0, RTLD_NOLOAD = 0x4;
        static readonly IntPtr RTLD_DEFAULT = IntPtr.Zero;
#elif UNITY_EDITOR_WIN
        [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr GetModuleHandleW(string name);
        [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr LoadLibraryW(string path);
        [DllImport("kernel32", CharSet = CharSet.Ansi, ExactSpelling = true, SetLastError = true)] static extern IntPtr GetProcAddress(IntPtr module, string name);
        [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool SetEnvironmentVariableW(string name, string value);
#endif

        public static bool IsWindows
        {
            get
            {
#if UNITY_EDITOR_WIN
                return true;
#else
                return false;
#endif
            }
        }

        public static bool IsMac
        {
            get
            {
#if UNITY_EDITOR_OSX
                return true;
#else
                return false;
#endif
            }
        }

        /// <summary>Separator of path lists in environment variables (PATH, XR_API_LAYER_PATH).</summary>
        public static char PathListSeparator => IsWindows ? ';' : ':';

        /// <summary>A symbol visible process-wide (macOS/Linux: RTLD_DEFAULT). Zero on Windows, which has no such lookup.</summary>
        public static IntPtr GlobalSymbol(string name)
        {
#if UNITY_EDITOR_OSX || UNITY_EDITOR_LINUX
            return dlsym(RTLD_DEFAULT, name);
#else
            return IntPtr.Zero;
#endif
        }

        /// <summary>Handle of a library that is already loaded (never loads it). On macOS/Linux this keeps it loaded.</summary>
        public static IntPtr LoadedLibrary(string path)
        {
            if (string.IsNullOrEmpty(path)) return IntPtr.Zero;
#if UNITY_EDITOR_OSX || UNITY_EDITOR_LINUX
            return dlopen(path, RTLD_NOLOAD | RTLD_NOW);
#elif UNITY_EDITOR_WIN
            return GetModuleHandleW(path);
#else
            return IntPtr.Zero;
#endif
        }

        /// <summary>Loads a library (or takes another reference to it): it stays loaded for the rest of the Editor session.</summary>
        public static IntPtr LoadLibrary(string path)
        {
            if (string.IsNullOrEmpty(path) || !File.Exists(path)) return IntPtr.Zero;
#if UNITY_EDITOR_OSX || UNITY_EDITOR_LINUX
            return dlopen(path, RTLD_NOW | RTLD_LOCAL);
#elif UNITY_EDITOR_WIN
            return LoadLibraryW(path);
#else
            return IntPtr.Zero;
#endif
        }

        public static IntPtr Symbol(IntPtr library, string name)
        {
            if (library == IntPtr.Zero) return IntPtr.Zero;
#if UNITY_EDITOR_OSX || UNITY_EDITOR_LINUX
            return dlsym(library, name);
#elif UNITY_EDITOR_WIN
            return GetProcAddress(library, name);
#else
            return IntPtr.Zero;
#endif
        }

        public static string LastError()
        {
#if UNITY_EDITOR_OSX || UNITY_EDITOR_LINUX
            IntPtr e = dlerror();
            return e == IntPtr.Zero ? "" : Marshal.PtrToStringAnsi(e);
#elif UNITY_EDITOR_WIN
            return "Windows error " + Marshal.GetLastWin32Error();
#else
            return "";
#endif
        }

        /// <summary>
        /// A C function of the OXRSys runtime (the active OpenXR runtime on the Mac). The runtime is only loaded in Play,
        /// so callers must not cache a failure. Zero on Windows and with any other runtime.
        /// </summary>
        public static IntPtr RuntimeSymbol(string name)
        {
#if UNITY_EDITOR_OSX
            IntPtr p = dlsym(RTLD_DEFAULT, name);
            if (p != IntPtr.Zero) return p;
            // The image ALREADY loaded, by path (NOLOAD never loads a second copy, which would have none of the live state).
            string json = Environment.GetEnvironmentVariable("XR_RUNTIME_JSON");
            if (string.IsNullOrEmpty(json)) return IntPtr.Zero;
            IntPtr handle = dlopen(Path.Combine(Path.GetDirectoryName(json) ?? "", "liboxrsys-runtime.dylib"), RTLD_NOLOAD | RTLD_NOW);
            return handle == IntPtr.Zero ? IntPtr.Zero : dlsym(handle, name);
#else
            return IntPtr.Zero;
#endif
        }

        /// <summary>Sets (or with null, removes) a variable in the process environment, where native code reads it too.</summary>
        public static void SetEnv(string name, string value)
        {
#if UNITY_EDITOR_OSX || UNITY_EDITOR_LINUX
            if (value == null) unsetenv(name); else setenv(name, value, 1);
#elif UNITY_EDITOR_WIN
            SetEnvironmentVariableW(name, value);
#endif
            Environment.SetEnvironmentVariable(name, value);
        }
    }
}
#endif
