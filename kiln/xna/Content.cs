// XNA's content files (.xnb), as built for Windows and for the Xbox 360. SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using Microsoft.Xna.Framework.Graphics;

namespace Microsoft.Xna.Framework.Content
{
    [Serializable]
    public class ContentLoadException : Exception
    {
        public ContentLoadException() { }
        public ContentLoadException(string message) : base(message) { }
        public ContentLoadException(string message, Exception inner) : base(message, inner) { }
    }

    public class ContentManager : IDisposable
    {
        readonly Dictionary<string, object> loaded = new Dictionary<string, object>(StringComparer.OrdinalIgnoreCase);
        public ContentManager(IServiceProvider services) : this(services, "") { }
        public ContentManager(IServiceProvider services, string root) { ServiceProvider = services; RootDirectory = root; }
        public IServiceProvider ServiceProvider { get; }
        public string RootDirectory { get; set; }

        public virtual T Load<T>(string assetName)
        {
            if (string.IsNullOrEmpty(assetName)) throw new ArgumentNullException(nameof(assetName));
            string key = assetName.Replace('\\', '/');
            if (!loaded.TryGetValue(key, out object o)) loaded[key] = o = Read(key);
            return o is T t ? t : throw new ContentLoadException("\"" + assetName + "\" is a " + o.GetType().Name + ", not a " + typeof(T).Name + ".");
        }
        public virtual void Unload()
        {
            foreach (var o in loaded.Values) (o as IDisposable)?.Dispose();
            loaded.Clear();
        }
        protected virtual void Dispose(bool disposing) { if (disposing) Unload(); }
        public void Dispose() { Dispose(true); GC.SuppressFinalize(this); }
        protected virtual Stream OpenStream(string assetName)
        {
            string path = Host.Find(Path.Combine(RootDirectory, assetName) + ".xnb");
            if (!File.Exists(path)) throw new ContentLoadException("The game's file \"" + assetName + ".xnb\" is missing.");
            return File.OpenRead(path);
        }

        object Read(string name)
        {
            byte[] d;
            using (var s = OpenStream(name)) using (var m = new MemoryStream()) { s.CopyTo(m); d = m.ToArray(); }
            if (d.Length < 10 || d[0] != 'X' || d[1] != 'N' || d[2] != 'B') throw new ContentLoadException("\"" + name + "\" isn't an XNA content file.");
            bool xbox = d[3] == 'x';
            byte[] body;
            if ((d[5] & 0x80) != 0) body = Unpack(d, name);
            else { body = new byte[d.Length - 10]; Array.Copy(d, 10, body, 0, body.Length); }
            var r = new BinaryReader(new MemoryStream(body), Encoding.UTF8);
            var readers = new string[Int7(r)];
            for (int i = 0; i < readers.Length; i++) { readers[i] = r.ReadString(); r.ReadInt32(); }
            Int7(r);   // shared resources
            int k = Int7(r);
            if (k == 0) return null;
            string reader = readers[k - 1].Split(',')[0];
            if (reader == "Microsoft.Xna.Framework.Content.Texture2DReader") return Picture(r, xbox, name);
            throw new ContentLoadException("\"" + name + "\" needs " + reader + ", which PocketKiln can't read yet.");
        }

        static int Int7(BinaryReader r)
        {
            int v = 0, at = 0; byte b;
            do { b = r.ReadByte(); v |= (b & 127) << at; at += 7; } while ((b & 128) != 0);
            return v;
        }

        // LZX in pieces, each with its size in front (big-endian; 0xFF, the piece's unpacked size and its size for an odd one)
        static unsafe byte[] Unpack(byte[] d, string name)
        {
            int length = BitConverter.ToInt32(d, 10), at = 14, n = 0;
            var packed = new byte[d.Length + 8];
            while (at + 2 <= d.Length)
            {
                int size;
                if (d[at] == 0xFF) { if (at + 5 > d.Length) break; size = d[at + 3] << 8 | d[at + 4]; at += 5; }
                else { size = d[at] << 8 | d[at + 1]; at += 2; }
                if (size == 0 || at + size > d.Length) break;
                Array.Copy(d, at, packed, n, size);
                n += size; at += size;
            }
            if (length < 0 || length > 1 << 29) throw new ContentLoadException("\"" + name + "\" is damaged.");
            var to = new byte[length];
            fixed (byte* p = packed) fixed (byte* q = to)
                if (Host.Lzx(p, n, q, length) != 0) throw new ContentLoadException("\"" + name + "\" is damaged.");
            return to;
        }

        Texture2D Picture(BinaryReader r, bool xbox, string name)
        {
            int format = r.ReadInt32(), w = r.ReadInt32(), h = r.ReadInt32(), levels = r.ReadInt32();
            var d = r.ReadBytes(r.ReadInt32());   // the full-size picture; the smaller copies after it aren't used
            var to = new byte[w * h * 4];
            switch ((SurfaceFormat)format)
            {
                case SurfaceFormat.Color: case SurfaceFormat.Bgr32:
                    if (d.Length < to.Length) throw new ContentLoadException("\"" + name + "\" is damaged.");
                    for (int i = 0; i < to.Length; i += 4)
                        if (xbox) { to[i] = d[i + 1]; to[i + 1] = d[i + 2]; to[i + 2] = d[i + 3]; to[i + 3] = d[i]; }   // A R G B
                        else { to[i] = d[i + 2]; to[i + 1] = d[i + 1]; to[i + 2] = d[i]; to[i + 3] = d[i + 3]; }        // B G R A
                    if (format == (int)SurfaceFormat.Bgr32) for (int i = 3; i < to.Length; i += 4) to[i] = 255;
                    break;
                case SurfaceFormat.Dxt1: case SurfaceFormat.Dxt3: case SurfaceFormat.Dxt5:
                    if (xbox) for (int i = 0; i + 1 < d.Length; i += 2) (d[i], d[i + 1]) = (d[i + 1], d[i]);
                    Dxt(d, w, h, format, to);
                    break;
                default: throw new ContentLoadException("\"" + name + "\" is a picture of a kind (" + format + ") PocketKiln can't read yet.");
            }
            var g = ServiceProvider?.GetService(typeof(IGraphicsDeviceService)) as IGraphicsDeviceService;
            return new Texture2D(g?.GraphicsDevice, w, h, to) { Name = name };
        }

        static void Dxt(byte[] d, int w, int h, int format, byte[] to)
        {
            int at = 0, size = format == 28 ? 8 : 16;
            var c = new byte[16]; var a = new int[8];
            for (int by = 0; by < h; by += 4)
                for (int bx = 0; bx < w; bx += 4, at += size)
                {
                    if (at + size > d.Length) return;
                    int k = at + size - 8;
                    int c0 = d[k] | d[k + 1] << 8, c1 = d[k + 2] | d[k + 3] << 8;
                    for (int i = 0; i < 2; i++)
                    {
                        int v = i == 0 ? c0 : c1, r5 = v >> 11, g6 = v >> 5 & 63, b5 = v & 31;
                        c[i * 4] = (byte)(r5 << 3 | r5 >> 2); c[i * 4 + 1] = (byte)(g6 << 2 | g6 >> 4); c[i * 4 + 2] = (byte)(b5 << 3 | b5 >> 2); c[i * 4 + 3] = 255;
                    }
                    bool four = c0 > c1 || format != 28;
                    for (int i = 0; i < 3; i++)
                    {
                        c[8 + i] = (byte)(four ? (2 * c[i] + c[4 + i]) / 3 : (c[i] + c[4 + i]) / 2);
                        c[12 + i] = (byte)(four ? (c[i] + 2 * c[4 + i]) / 3 : 0);
                    }
                    c[11] = 255; c[15] = (byte)(four ? 255 : 0);
                    ulong bits = 0;
                    if (format == 32)
                    {
                        a[0] = d[at]; a[1] = d[at + 1];
                        for (int i = 2; i < 8; i++) a[i] = a[0] > a[1] ? ((8 - i) * a[0] + (i - 1) * a[1]) / 7 : i < 6 ? ((6 - i) * a[0] + (i - 1) * a[1]) / 5 : i == 6 ? 0 : 255;
                        for (int i = 0; i < 6; i++) bits |= (ulong)d[at + 2 + i] << 8 * i;
                    }
                    for (int y = 0; y < 4 && by + y < h; y++)
                        for (int x = 0; x < 4 && bx + x < w; x++)
                        {
                            int s = (d[k + 4 + y] >> 2 * x & 3) * 4, o = ((by + y) * w + bx + x) * 4;
                            to[o] = c[s]; to[o + 1] = c[s + 1]; to[o + 2] = c[s + 2];
                            to[o + 3] = format == 28 ? c[s + 3] : format == 32 ? (byte)a[(int)(bits >> 3 * (4 * y + x) & 7)]
                                : (byte)((d[at + 2 * y + x / 2] >> 4 * (x & 1) & 15) * 17);
                        }
                }
        }
    }
}
