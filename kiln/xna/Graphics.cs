// XNA's 2D graphics: the device, textures and SpriteBatch. SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace Microsoft.Xna.Framework.Graphics
{
    [Serializable]
    public struct Color : IEquatable<Color>
    {
        uint argb;   // as XNA 3.1 packs it
        public Color(byte r, byte g, byte b) : this(r, g, b, (byte)255) { }
        public Color(byte r, byte g, byte b, byte a) { argb = (uint)a << 24 | (uint)r << 16 | (uint)g << 8 | b; }
        public Color(Color rgb, byte a) { argb = rgb.argb & 0xFFFFFF | (uint)a << 24; }
        static byte To(float f) => (byte)Math.Max(0, Math.Min(255, Math.Round(f * 255)));
        public Color(float r, float g, float b) : this(To(r), To(g), To(b)) { }
        public Color(float r, float g, float b, float a) : this(To(r), To(g), To(b), To(a)) { }
        public Color(Color rgb, float a) : this(rgb, To(a)) { }
        public byte R { get => (byte)(argb >> 16); set => argb = argb & 0xFF00FFFF | (uint)value << 16; }
        public byte G { get => (byte)(argb >> 8); set => argb = argb & 0xFFFF00FF | (uint)value << 8; }
        public byte B { get => (byte)argb; set => argb = argb & 0xFFFFFF00 | value; }
        public byte A { get => (byte)(argb >> 24); set => argb = argb & 0x00FFFFFF | (uint)value << 24; }
        public uint PackedValue { get => argb; set => argb = value; }
        internal uint Rgba => argb & 0xFF00FF00 | argb >> 16 & 0xFF | (argb & 0xFF) << 16;
        public static Color Black => new Color(0, 0, 0);
        public static Color White => new Color(255, 255, 255);
        public static Color TransparentBlack => new Color(0, 0, 0, 0);
        public static Color TransparentWhite => new Color(255, 255, 255, 0);
        public static Color CornflowerBlue => new Color(100, 149, 237);
        public static Color Red => new Color(255, 0, 0);
        public static Color Green => new Color(0, 128, 0);
        public static Color Blue => new Color(0, 0, 255);
        public static Color Yellow => new Color(255, 255, 0);
        public static Color Orange => new Color(255, 165, 0);
        public static Color Gray => new Color(128, 128, 128);
        public static bool operator ==(Color a, Color b) => a.argb == b.argb;
        public static bool operator !=(Color a, Color b) => a.argb != b.argb;
        public bool Equals(Color o) => argb == o.argb;
        public override bool Equals(object o) => o is Color c && c.argb == argb;
        public override int GetHashCode() => argb.GetHashCode();
    }

    public enum SpriteBlendMode { None, AlphaBlend, Additive }
    public enum SpriteSortMode { Immediate, Texture, Deferred, BackToFront, FrontToBack }
    public enum SaveStateMode { None, SaveState }
    [Flags] public enum SpriteEffects { None = 0, FlipHorizontally = 1, FlipVertically = 0x100 }
    [Flags] public enum ClearOptions { Target = 1, DepthBuffer = 2, Stencil = 4 }
    public enum SurfaceFormat { Unknown = -1, Color = 1, Bgr32 = 2, Dxt1 = 28, Dxt3 = 30, Dxt5 = 32 }

    [Serializable]
    public struct Viewport
    {
        public int X { get; set; }
        public int Y { get; set; }
        public int Width { get; set; }
        public int Height { get; set; }
        public float MinDepth { get; set; }
        public float MaxDepth { get; set; }
        public float AspectRatio => Height == 0 ? 0 : (float)Width / Height;
        public Rectangle TitleSafeArea => new Rectangle(X, Y, Width, Height);
    }

    public interface IGraphicsDeviceService
    {
        GraphicsDevice GraphicsDevice { get; }
        event EventHandler DeviceCreated;
        event EventHandler DeviceDisposing;
        event EventHandler DeviceReset;
        event EventHandler DeviceResetting;
    }

    public class GraphicsDevice : IDisposable
    {
        internal GraphicsDevice() { if (Host.GlInit() == 0) throw new InvalidOperationException("The screen couldn't be set up."); }
        internal void Size(int w, int h) { Host.BackBuffer(w, h); Viewport = new Viewport { Width = w, Height = h, MaxDepth = 1 }; }
        public Viewport Viewport { get; set; }
        public bool IsDisposed { get; private set; }
        public void Clear(Color c) => Host.Clear(c.R / 255f, c.G / 255f, c.B / 255f, c.A / 255f);
        public void Clear(ClearOptions options, Color c, float depth, int stencil) { if ((options & ClearOptions.Target) != 0) Clear(c); }
        public void Present() => Host.Present();
        public void Dispose() => IsDisposed = true;
    }

    public abstract class GraphicsResource : IDisposable
    {
        public GraphicsDevice GraphicsDevice { get; internal set; }
        public string Name { get; set; }
        public object Tag { get; set; }
        public bool IsDisposed { get; private set; }
        public event EventHandler Disposing;
        protected virtual void Dispose(bool disposing) { }
        public void Dispose()
        {
            if (IsDisposed) return;
            Disposing?.Invoke(this, EventArgs.Empty);
            IsDisposed = true;
            Dispose(true);
            GC.SuppressFinalize(this);
        }
    }
    public abstract class Texture : GraphicsResource { }

    public class Texture2D : Texture
    {
        internal uint gl;
        internal unsafe Texture2D(GraphicsDevice device, int width, int height, byte[] rgba)
        {
            GraphicsDevice = device; Width = width; Height = height;
            fixed (byte* p = rgba) gl = Host.TexCreate(p, width, height);
        }
        public int Width { get; }
        public int Height { get; }
        public int LevelCount => 1;
        public SurfaceFormat Format => SurfaceFormat.Color;
        protected override void Dispose(bool disposing) { if (gl != 0) Host.TexDelete(gl); gl = 0; }
    }

    public class SpriteBatch : GraphicsResource
    {
        [StructLayout(LayoutKind.Sequential)] struct V { public float x, y, u, v; public uint c; }
        struct Item { public Texture2D t; public float depth; public int at; }
        V[] vs = new V[4 * 256];
        readonly List<Item> items = new List<Item>();
        SpriteBlendMode blend; SpriteSortMode sort; bool on;

        public SpriteBatch(GraphicsDevice device) { GraphicsDevice = device ?? throw new ArgumentNullException(nameof(device)); }
        public void Begin() => Begin(SpriteBlendMode.AlphaBlend, SpriteSortMode.Deferred, SaveStateMode.None);
        public void Begin(SpriteBlendMode blend) => Begin(blend, SpriteSortMode.Deferred, SaveStateMode.None);
        public void Begin(SpriteBlendMode blend, SpriteSortMode sort, SaveStateMode save)
        {
            if (on) throw new InvalidOperationException("Begin can't be called again until End has been called.");
            on = true; this.blend = blend; this.sort = sort;
        }
        public void End()
        {
            if (!on) throw new InvalidOperationException("Begin must be called before End.");
            Flush();
            on = false;
        }

        public void Draw(Texture2D t, Vector2 at, Color c) => Add(t, at.X, at.Y, t.Width, t.Height, null, c, 0, default, 0, 0);
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Color c)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w, h, from, c, 0, default, 0, 0); }
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Color c, float turn, Vector2 origin, float scale, SpriteEffects fx, float depth)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w * scale, h * scale, from, c, turn, origin, fx, depth); }
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Color c, float turn, Vector2 origin, Vector2 scale, SpriteEffects fx, float depth)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w * scale.X, h * scale.Y, from, c, turn, origin, fx, depth); }
        public void Draw(Texture2D t, Rectangle to, Color c) => Add(t, to.X, to.Y, to.Width, to.Height, null, c, 0, default, 0, 0);
        public void Draw(Texture2D t, Rectangle to, Rectangle? from, Color c) => Add(t, to.X, to.Y, to.Width, to.Height, from, c, 0, default, 0, 0);
        public void Draw(Texture2D t, Rectangle to, Rectangle? from, Color c, float turn, Vector2 origin, SpriteEffects fx, float depth)
            => Add(t, to.X, to.Y, to.Width, to.Height, from, c, turn, origin, fx, depth);

        static void Size(Texture2D t, Rectangle? from, out float w, out float h)
        {
            if (t == null) throw new ArgumentNullException("texture");
            w = from?.Width ?? t.Width; h = from?.Height ?? t.Height;
        }

        void Add(Texture2D t, float x, float y, float w, float h, Rectangle? from, Color c, float turn, Vector2 origin, SpriteEffects fx, float depth)
        {
            if (t == null) throw new ArgumentNullException("texture");
            if (!on) throw new InvalidOperationException("Begin must be called before Draw.");
            var s = from ?? new Rectangle(0, 0, t.Width, t.Height);
            float ox = s.Width == 0 ? 0 : origin.X * w / s.Width, oy = s.Height == 0 ? 0 : origin.Y * h / s.Height;
            float u0 = (float)s.X / t.Width, v0 = (float)s.Y / t.Height, u1 = (float)s.Right / t.Width, v1 = (float)s.Bottom / t.Height;
            if ((fx & SpriteEffects.FlipHorizontally) != 0) (u0, u1) = (u1, u0);
            if ((fx & SpriteEffects.FlipVertically) != 0) (v0, v1) = (v1, v0);
            int at = items.Count * 4;
            if (at + 4 > vs.Length) Array.Resize(ref vs, vs.Length * 2);
            uint k = c.Rgba;
            float cos = 1, sin = 0;
            if (turn != 0) { cos = (float)Math.Cos(turn); sin = (float)Math.Sin(turn); }
            for (int i = 0; i < 4; i++)
            {
                float px = ((i & 1) != 0 ? w : 0) - ox, py = ((i & 2) != 0 ? h : 0) - oy;
                vs[at + i] = new V { x = x + px * cos - py * sin, y = y + px * sin + py * cos, u = (i & 1) != 0 ? u1 : u0, v = (i & 2) != 0 ? v1 : v0, c = k };
            }
            items.Add(new Item { t = t, depth = depth, at = at });
            if (sort == SpriteSortMode.Immediate) Flush();
        }

        V[] ordered = new V[0];
        unsafe void Flush()
        {
            if (items.Count == 0) return;
            var from = vs;
            if (sort == SpriteSortMode.BackToFront || sort == SpriteSortMode.FrontToBack || sort == SpriteSortMode.Texture)
            {
                var o = new int[items.Count];
                for (int i = 0; i < o.Length; i++) o[i] = i;
                Array.Sort(o, (a, b) =>
                {
                    int d = sort == SpriteSortMode.Texture ? items[a].t.gl.CompareTo(items[b].t.gl)
                          : sort == SpriteSortMode.BackToFront ? items[b].depth.CompareTo(items[a].depth) : items[a].depth.CompareTo(items[b].depth);
                    return d != 0 ? d : a - b;
                });
                if (ordered.Length < items.Count * 4) ordered = new V[vs.Length];
                var list = new Item[o.Length];
                for (int i = 0; i < o.Length; i++) { list[i] = items[o[i]]; Array.Copy(vs, o[i] * 4, ordered, i * 4, 4); }
                items.Clear(); items.AddRange(list);
                from = ordered;
            }
            fixed (V* p = from)
                for (int i = 0; i < items.Count;)
                {
                    int n = i + 1;
                    while (n < items.Count && items[n].t == items[i].t) n++;
                    Host.Quads(items[i].t.gl, p + i * 4, n - i, (int)blend);
                    i = n;
                }
            items.Clear();
        }
    }
}
