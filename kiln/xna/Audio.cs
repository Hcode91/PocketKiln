// XACT, XNA's sound system: the settings (.xgs), sound bank (.xsb) and wave bank (.xwb) files, from Windows or the
// Xbox 360 (the same files with their bytes the other way round), and cues. SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace Microsoft.Xna.Framework.Audio
{
    public enum AudioStopOptions { AsAuthored, Immediate }

    internal sealed class Bytes
    {
        readonly byte[] d; readonly bool big;
        public int At;
        public Bytes(byte[] data, bool bigEndian) { d = data; big = bigEndian; }
        public int Length => d.Length;
        public byte U8() => d[At++];
        public int U16() { int a = U8(), b = U8(); return big ? a << 8 | b : b << 8 | a; }
        public int S16() => (short)U16();
        public uint U32() { uint a = (uint)U16(), b = (uint)U16(); return big ? a << 16 | b : b << 16 | a; }
        public Bytes Go(long at) { At = checked((int)at); return this; }
        public string Text() { int s = At; while (d[At] != 0) At++; return Encoding.ASCII.GetString(d, s, At++ - s); }
        public static Bytes Open(string file, string magic, string what)
        {
            string path = Host.Find(file);
            if (!File.Exists(path)) throw new FileNotFoundException("The game's " + what + " \"" + file + "\" is missing.");
            var d = File.ReadAllBytes(path);
            string m = d.Length > 4 ? Encoding.ASCII.GetString(d, 0, 4) : "";
            char[] back = magic.ToCharArray(); Array.Reverse(back);
            if (m == magic) return new Bytes(d, false);
            if (m == new string(back)) return new Bytes(d, true);
            throw new InvalidOperationException("\"" + file + "\" isn't a " + what + " PocketKiln can read.");
        }
        // XACT keeps volumes as a byte on a curve: 0xB4 is as recorded, 0x5A is 12 dB quieter
        public static float Volume(int v) => v == 0 ? 0 : (float)Math.Pow(10, ((-96.0 - 67.7385212334047) / (1 + Math.Pow(v / 80.1748600297963, 0.432254984608615)) + 67.7385212334047) / 20);
    }

    public class AudioEngine : IDisposable
    {
        internal readonly Dictionary<string, WaveBank> banks = new Dictionary<string, WaveBank>(StringComparer.OrdinalIgnoreCase);
        internal readonly List<Category> categories = new List<Category>();
        internal readonly List<Cue> playing = new List<Cue>();
        public const int ContentVersion = 45;
        public AudioEngine(string settingsFile)
        {
            var b = Bytes.Open(settingsFile, "XGSF", "sound settings file");
            int n = b.Go(19).U16();
            long at = b.Go(33).U32();
            b.Go(at);
            var parents = new int[n];
            for (int i = 0; i < n; i++)
            {
                b.At += 6;
                parents[i] = b.U16();
                categories.Add(new Category(this, Bytes.Volume(b.U8())));
                b.At++;
            }
            for (int i = 0; i < n; i++) if (parents[i] < n && parents[i] != i) categories[i].parent = categories[parents[i]];
            b.Go(b.Go(57).U32());
            for (int i = 0; i < n; i++) categories[i].name = b.Text();
        }
        public AudioEngine(string settingsFile, TimeSpan lookAhead, string renderer) : this(settingsFile) { }
        public AudioCategory GetCategory(string name) => new AudioCategory(categories.Find(c => c.name == name) ?? throw new InvalidOperationException("No sound category \"" + name + "\"."));
        public void Update() => playing.RemoveAll(c => { c.Look(); return c.IsStopped; });
        public void SetGlobalVariable(string name, float value) { }
        public float GetGlobalVariable(string name) => 0;
        public bool IsDisposed { get; private set; }
        public void Dispose() => IsDisposed = true;
    }

    /// <summary>A category as games hold it.</summary>
    public struct AudioCategory : IEquatable<AudioCategory>
    {
        readonly Category c;
        internal AudioCategory(Category c) { this.c = c; }
        public string Name => c.name;
        public void SetVolume(float volume) => c.SetVolume(volume);
        public void Pause() => c.Pause();
        public void Resume() => c.Resume();
        public void Stop(AudioStopOptions options) => c.Stop(options);
        public bool Equals(AudioCategory o) => c == o.c;
        public override bool Equals(object o) => o is AudioCategory a && a.c == c;
        public override int GetHashCode() => c?.GetHashCode() ?? 0;
        public static bool operator ==(AudioCategory a, AudioCategory b) => a.c == b.c;
        public static bool operator !=(AudioCategory a, AudioCategory b) => a.c != b.c;
    }
    internal sealed class Category
    {
        internal string name; internal Category parent; readonly AudioEngine engine; readonly float authored; float set = 1;
        internal Category(AudioEngine e, float volume) { engine = e; authored = volume; }
        internal float Now => authored * set * (parent?.Now ?? 1);
        internal bool Within(Category c) => this == c || parent != null && parent.Within(c);
        public string Name => name;
        IEnumerable<Cue> Mine() => engine.playing.FindAll(c => c.category != null && c.category.Within(this));
        public void SetVolume(float volume) { set = volume; foreach (var c in Mine()) c.Level(); }
        public void Pause() { foreach (var c in Mine()) c.Pause(); }
        public void Resume() { foreach (var c in Mine()) c.Resume(); }
        public void Stop(AudioStopOptions options) { foreach (var c in Mine()) c.Stop(options); }
    }

    public class WaveBank : IDisposable
    {
        struct Entry { public uint format, frames, from, length, loopFrom, loopLength; }
        readonly Entry[] entries; readonly int[] waves; readonly string path; readonly bool big;
        internal readonly string name;
        public WaveBank(AudioEngine engine, string file) : this(engine, file, 0, 0) { }
        public WaveBank(AudioEngine engine, string file, int offset, short packetSize)
        {
            path = Host.Find(file);
            if (!File.Exists(path)) throw new FileNotFoundException("The game's wave bank \"" + file + "\" is missing.");
            // the samples can be tens of megabytes: read each sound when it's first wanted, not the lot
            using var s = File.OpenRead(path);
            var head = new byte[Math.Min(s.Length, 52)];
            s.ReadExactly(head);
            string magic = Encoding.ASCII.GetString(head, 0, 4);
            if (magic != "WBND" && magic != "DNBW") throw new InvalidOperationException("\"" + file + "\" isn't a wave bank PocketKiln can read.");
            big = magic == "DNBW";
            var b = new Bytes(head, big); b.Go(12);
            var seg = new uint[10];
            for (int i = 0; i < 10; i++) seg[i] = b.U32();
            var info = new byte[seg[8]];
            s.Position = 0; s.ReadExactly(info);
            b = new Bytes(info, big);
            b.Go(seg[0]); b.U32();
            int n = (int)b.U32(); name = b.Text(); int size = (int)b.Go(seg[0] + 72).U32();
            if (size < 24) throw new InvalidOperationException("\"" + file + "\" is a compact wave bank, which PocketKiln can't read yet.");
            entries = new Entry[n]; waves = new int[n];
            for (int i = 0; i < n; i++)
            {
                b.Go(seg[2] + (long)i * size);
                entries[i] = new Entry { frames = b.U32() >> 4, format = b.U32(), from = seg[8] + b.U32(), length = b.U32(), loopFrom = b.U32(), loopLength = b.U32() };
            }
            engine.banks[name] = this;
        }
        internal int LoopFrom(int i) => (int)entries[i].loopFrom;
        internal int LoopFrames(int i) => (int)entries[i].loopLength;
        internal unsafe int Wave(int i)
        {
            if (i < 0 || i >= entries.Length) return 0;
            if (waves[i] != 0) return waves[i];
            var e = entries[i];
            int tag = (int)(e.format & 3), channels = (int)(e.format >> 2 & 7), rate = (int)(e.format >> 5 & 0x3FFFF);
            bool wide = e.format >> 31 != 0;
            if (tag > 1 || channels < 1 || channels > 2) { Host.Log("sound " + i + " of " + name + " is of a kind (" + tag + ", " + channels + " channels) PocketKiln can't play yet"); return waves[i] = -1; }
            var d = new byte[e.length];
            using (var s = File.OpenRead(path)) { s.Position = e.from; s.ReadExactly(d); }
            if (tag == 1)   // XMA2, the Xbox 360's own compression
            {
                var x = new short[checked((int)e.frames * channels)];
                int got;
                fixed (byte* a = d) fixed (short* q = x) got = Host.Xma(a, d.Length, channels, rate, q, (int)e.frames);
                if (got <= 0) { Host.Log("sound " + i + " of " + name + " couldn't be decoded"); return waves[i] = -1; }
                fixed (short* q = x) return waves[i] = Host.Wave(q, got, channels, rate);
            }
            var p = new short[wide ? d.Length / 2 : d.Length];
            for (int k = 0; k < p.Length; k++)
                p[k] = !wide ? (short)(d[k] - 128 << 8) : (short)(big ? d[2 * k] << 8 | d[2 * k + 1] : d[2 * k + 1] << 8 | d[2 * k]);
            fixed (short* q = p) return waves[i] = Host.Wave(q, p.Length / channels, channels, rate);
        }
        public bool IsPrepared => true;
        public bool IsInUse => false;
        public bool IsDisposed { get; private set; }
        public void Dispose() => IsDisposed = true;
    }

    public class SoundBank : IDisposable
    {
        internal struct Play { public int bank, wave, loops; public float volume; }
        internal sealed class Sound { public int category; public float volume, pitch; public List<Play> plays = new List<Play>(); }
        internal readonly AudioEngine engine; internal readonly string[] bankNames;
        readonly Dictionary<string, Sound> cues = new Dictionary<string, Sound>(StringComparer.OrdinalIgnoreCase);
        public SoundBank(AudioEngine engine, string file)
        {
            this.engine = engine;
            var b = Bytes.Open(file, "SDBK", "sound bank");
            b.Go(19);
            int simple = b.U16(), complex = b.U16(); b.U16(); b.U16();
            int banks = b.U8(); b.U16(); b.U16(); b.U16();
            long simpleAt = b.U32(), complexAt = b.U32(), names = b.U32(); b.U32(); b.U32(); b.U32();
            long banksAt = b.U32();
            bankNames = new string[banks];
            for (int i = 0; i < banks; i++) bankNames[i] = b.Go(banksAt + 64L * i).Text();
            var at = new long[simple];
            for (int i = 0; i < simple; i++) { b.Go(simpleAt + 5L * i).U8(); at[i] = b.U32(); }
            b.Go(names);
            var name = new string[simple + complex];
            for (int i = 0; i < name.Length; i++) name[i] = b.Text();
            for (int i = 0; i < simple; i++) cues[name[i]] = Read(b, at[i]);
            for (int i = 0; i < complex; i++)
            {
                b.Go(complexAt + 15L * i);
                int flags = b.U8(); long to = b.U32();
                if ((flags & 4) != 0) cues[name[simple + i]] = Read(b, to);
                else { Host.Log("cue \"" + name[simple + i] + "\" has variations, which PocketKiln can't play yet"); cues[name[simple + i]] = new Sound(); }
            }
        }

        static Sound Read(Bytes b, long at)
        {
            b.Go(at);
            int flags = b.U8();
            var s = new Sound { category = b.U16(), volume = Bytes.Volume(b.U8()), pitch = b.S16() / 1000f };   // in octave tenths of a cent
            b.U8(); b.U16();
            if ((flags & 1) == 0) { int wave = b.U16(); s.plays.Add(new Play { bank = b.U8(), wave = wave, volume = 1 }); return s; }
            int clips = b.U8();
            if ((flags & 14) != 0) { int size = b.U16(); b.At += size - 2; }   // links to variables
            if ((flags & 16) != 0) { int size = b.U16(); b.At += size - 2; }   // effects
            for (int i = 0; i < clips; i++)
            {
                float volume = Bytes.Volume(b.U8());
                long to = b.U32(); b.U32();
                int back = b.At;
                Clip(b.Go(to), volume, s);
                b.At = back;
            }
            return s;
        }

        // what a clip does, as it starts: the waves it plays
        static void Clip(Bytes b, float volume, Sound s)
        {
            int n = b.U8();
            for (int i = 0; i < n; i++)
            {
                uint info = b.U32(); b.U16(); b.U8();
                int type = (int)(info & 31);
                if (type == 1) { b.U8(); int wave = b.U16(), bank = b.U8(), loops = b.U8(); b.U16(); b.U16(); s.plays.Add(new Play { bank = bank, wave = wave, loops = loops, volume = volume }); }
                else if (type == 4)
                {
                    b.U8(); int wave = b.U16(), bank = b.U8(), loops = b.U8(); b.U16(); b.U16();
                    b.S16(); b.S16(); float v = Bytes.Volume(b.U8()); b.U8(); b.At += 4 * 4; b.U16();
                    s.plays.Add(new Play { bank = bank, wave = wave, loops = loops, volume = volume * v });
                }
                else { Host.Log("a sound does something (" + type + ") PocketKiln doesn't do yet"); return; }
            }
        }

        public Cue GetCue(string name)
        {
            if (string.IsNullOrEmpty(name)) throw new ArgumentNullException(nameof(name));
            return cues.TryGetValue(name, out var s) ? new Cue(this, name, s) : throw new ArgumentException("The sound bank has no cue \"" + name + "\".");
        }
        public void PlayCue(string name) => GetCue(name).Play();
        public bool IsInUse => false;
        public bool IsDisposed { get; private set; }
        public void Dispose() => IsDisposed = true;
    }

    public sealed class Cue : IDisposable
    {
        readonly SoundBank bank; readonly SoundBank.Sound sound; readonly List<(int voice, float volume)> voices = new List<(int, float)>();
        internal readonly Category category;
        internal Cue(SoundBank b, string name, SoundBank.Sound s)
        { bank = b; Name = name; sound = s; category = s.category < b.engine.categories.Count ? b.engine.categories[s.category] : null; }
        public string Name { get; }
        public bool IsCreated => true;
        public bool IsPreparing => false;
        public bool IsPrepared => !IsPlaying && !IsStopped && !played;
        public bool IsPlaying { get; private set; }
        public bool IsPaused { get; private set; }
        public bool IsStopped { get; private set; }
        public bool IsStopping => false;
        public bool IsDisposed { get; private set; }
        bool played;
        float Base => sound.volume * (category?.Now ?? 1);
        public void Play()
        {
            if (played) throw new InvalidOperationException("The cue \"" + Name + "\" has already been played.");
            played = true;
            foreach (var p in sound.plays)
            {
                if (p.bank >= bank.bankNames.Length || !bank.engine.banks.TryGetValue(bank.bankNames[p.bank], out var w)) continue;
                int wave = w.Wave(p.wave);
                if (wave <= 0) continue;
                voices.Add((Host.Voice(wave, p.loops == 255 ? -1 : p.loops, Base * p.volume, (float)Math.Pow(2, sound.pitch), w.LoopFrom(p.wave), w.LoopFrames(p.wave)), p.volume));
            }
            IsPlaying = true;
            bank.engine.playing.Add(this);
        }
        internal void Level() { foreach (var v in voices) Host.VoiceSet(v.voice, 3, Base * v.volume); }
        internal void Look()
        {
            if (!IsPlaying) return;
            foreach (var v in voices) if (Host.VoicePlaying(v.voice) != 0) return;
            IsPlaying = false; IsStopped = true;
        }
        public void Pause() { if (!IsPlaying) return; IsPaused = true; foreach (var v in voices) Host.VoiceSet(v.voice, 0, 0); }
        public void Resume() { if (!IsPaused) return; IsPaused = false; foreach (var v in voices) Host.VoiceSet(v.voice, 1, 0); }
        public void Stop(AudioStopOptions options)
        {
            foreach (var v in voices) Host.VoiceSet(v.voice, 2, 0);
            IsPlaying = IsPaused = false; IsStopped = true;
        }
        public void SetVariable(string name, float value) { }
        public float GetVariable(string name) => 0;
        public void Dispose() { if (IsPlaying) Stop(AudioStopOptions.Immediate); IsDisposed = true; }
    }
}
