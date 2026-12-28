// PocketKiln's stand-in for Microsoft's XNA Framework (what an XNA game's own code calls): this side is C#, run by the
// .NET runtime with the game; the screen, pad and sound are PocketKiln's (kiln/runtime/xna_host.cpp).
// Written from XNA's public documentation. SPDX-License-Identifier: MIT
using System;
using System.IO;
using System.Runtime.CompilerServices;

// (any version of XNA a game asks for)
[assembly: System.Reflection.AssemblyVersion("99.0.0.0")]

namespace Microsoft.Xna.Framework
{
    internal static unsafe class Host
    {
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern string GameDir();
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern string SaveDir();
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Trial();
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern void Log(string text);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int GlInit();
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern void BackBuffer(int width, int height);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern void Present();
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Quit();     // the player left, or the runtime is closing
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern void Clear(float r, float g, float b, float a);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern uint TexCreate(byte* rgba, int width, int height);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern void TexDelete(uint tex);
        // vertices: x, y, u, v as floats and the colour as RGBA bytes, four to a sprite; blend as SpriteBlendMode
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern void Quads(uint tex, void* vertices, int quads, int blend);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Pad(int* state);        // buttons, lt, rt, lx, ly, rx, ry
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Key(int vk);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Lzx(byte* data, int size, byte* to, int length);
        // sound: a wave (16-bit samples, copied), and voices playing waves
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Wave(short* samples, int frames, int channels, int rate);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Xma(byte* data, int size, int channels, int rate, short* to, int most);   // frames, or -1
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Voice(int wave, int loops, float volume, float pitch, int loopFrom, int loopFrames);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern void VoiceSet(int voice, int what, float value);   // 0 pause, 1 resume, 2 stop, 3 volume
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int VoicePlaying(int voice);
        // achievements: the rule of the i-th (null past the last), whether it's unlocked already, and unlocking it
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern string AchievementRule(int index);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern int Unlocked(int index);
        [MethodImpl(MethodImplOptions.InternalCall)] internal static extern void Unlock(int index);

        /// <summary>Runs the game's program (called by xna_host.cpp). What stops it with an error goes in the log.</summary>
        internal static int Start(string exe)
        {
            try
            {
                Directory.SetCurrentDirectory(GameDir());
                // errors the game catches itself and says nothing about: the first few go in the log
                int told = 0;
                AppDomain.CurrentDomain.FirstChanceException += (sender, x) =>
                {
                    if (told >= 20) return;
                    told++;
                    string at = x.Exception.StackTrace ?? "";
                    Log("(" + x.Exception.GetType().Name + ": " + x.Exception.Message + (at.Length > 0 ? " " + at.Split('\n')[0].Trim() : "") + ")");
                };
                var main = System.Reflection.Assembly.LoadFrom(exe).EntryPoint;
                if (main == null) { Log("the game's program has nowhere to start"); return 1; }
                object r = main.Invoke(null, main.GetParameters().Length == 0 ? null : new object[] { new string[0] });
                return r is int code ? code : 0;
            }
            catch (Exception e)
            {
                Log("the game stopped with an error:\n" + ((e as System.Reflection.TargetInvocationException)?.InnerException ?? e));
                return 1;
            }
        }

        /// <summary>A file of the game's, however its path is written (the Xbox and Windows don't mind case or slashes).</summary>
        internal static string Find(string path)
        {
            path = path.Replace('\\', '/');
            string at = Path.IsPathRooted(path) ? "/" : GameDir();
            foreach (var part in path.Split('/'))
            {
                if (part.Length == 0 || part == ".") continue;
                string next = Path.Combine(at, part);
                if (!File.Exists(next) && !Directory.Exists(next) && Directory.Exists(at))
                    foreach (var e in Directory.GetFileSystemEntries(at))
                        if (string.Equals(Path.GetFileName(e), part, StringComparison.OrdinalIgnoreCase)) { next = e; break; }
                at = next;
            }
            return at;
        }
    }
}
