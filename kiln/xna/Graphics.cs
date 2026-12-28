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
        public static Color TransparentBlack => new Color(0, 0, 0, 0);
        public static Color TransparentWhite => new Color(255, 255, 255, 0);
        public static Color AliceBlue => new Color(240, 248, 255);
        public static Color AntiqueWhite => new Color(250, 235, 215);
        public static Color Aqua => new Color(0, 255, 255);
        public static Color Aquamarine => new Color(127, 255, 212);
        public static Color Azure => new Color(240, 255, 255);
        public static Color Beige => new Color(245, 245, 220);
        public static Color Bisque => new Color(255, 228, 196);
        public static Color Black => new Color(0, 0, 0);
        public static Color BlanchedAlmond => new Color(255, 235, 205);
        public static Color Blue => new Color(0, 0, 255);
        public static Color BlueViolet => new Color(138, 43, 226);
        public static Color Brown => new Color(165, 42, 42);
        public static Color BurlyWood => new Color(222, 184, 135);
        public static Color CadetBlue => new Color(95, 158, 160);
        public static Color Chartreuse => new Color(127, 255, 0);
        public static Color Chocolate => new Color(210, 105, 30);
        public static Color Coral => new Color(255, 127, 80);
        public static Color CornflowerBlue => new Color(100, 149, 237);
        public static Color Cornsilk => new Color(255, 248, 220);
        public static Color Crimson => new Color(220, 20, 60);
        public static Color Cyan => new Color(0, 255, 255);
        public static Color DarkBlue => new Color(0, 0, 139);
        public static Color DarkCyan => new Color(0, 139, 139);
        public static Color DarkGoldenrod => new Color(184, 134, 11);
        public static Color DarkGray => new Color(169, 169, 169);
        public static Color DarkGreen => new Color(0, 100, 0);
        public static Color DarkKhaki => new Color(189, 183, 107);
        public static Color DarkMagenta => new Color(139, 0, 139);
        public static Color DarkOliveGreen => new Color(85, 107, 47);
        public static Color DarkOrange => new Color(255, 140, 0);
        public static Color DarkOrchid => new Color(153, 50, 204);
        public static Color DarkRed => new Color(139, 0, 0);
        public static Color DarkSalmon => new Color(233, 150, 122);
        public static Color DarkSeaGreen => new Color(143, 188, 143);
        public static Color DarkSlateBlue => new Color(72, 61, 139);
        public static Color DarkSlateGray => new Color(47, 79, 79);
        public static Color DarkTurquoise => new Color(0, 206, 209);
        public static Color DarkViolet => new Color(148, 0, 211);
        public static Color DeepPink => new Color(255, 20, 147);
        public static Color DeepSkyBlue => new Color(0, 191, 255);
        public static Color DimGray => new Color(105, 105, 105);
        public static Color DodgerBlue => new Color(30, 144, 255);
        public static Color Firebrick => new Color(178, 34, 34);
        public static Color FloralWhite => new Color(255, 250, 240);
        public static Color ForestGreen => new Color(34, 139, 34);
        public static Color Fuchsia => new Color(255, 0, 255);
        public static Color Gainsboro => new Color(220, 220, 220);
        public static Color GhostWhite => new Color(248, 248, 255);
        public static Color Gold => new Color(255, 215, 0);
        public static Color Goldenrod => new Color(218, 165, 32);
        public static Color Gray => new Color(128, 128, 128);
        public static Color Green => new Color(0, 128, 0);
        public static Color GreenYellow => new Color(173, 255, 47);
        public static Color Honeydew => new Color(240, 255, 240);
        public static Color HotPink => new Color(255, 105, 180);
        public static Color IndianRed => new Color(205, 92, 92);
        public static Color Indigo => new Color(75, 0, 130);
        public static Color Ivory => new Color(255, 255, 240);
        public static Color Khaki => new Color(240, 230, 140);
        public static Color Lavender => new Color(230, 230, 250);
        public static Color LavenderBlush => new Color(255, 240, 245);
        public static Color LawnGreen => new Color(124, 252, 0);
        public static Color LemonChiffon => new Color(255, 250, 205);
        public static Color LightBlue => new Color(173, 216, 230);
        public static Color LightCoral => new Color(240, 128, 128);
        public static Color LightCyan => new Color(224, 255, 255);
        public static Color LightGoldenrodYellow => new Color(250, 250, 210);
        public static Color LightGreen => new Color(144, 238, 144);
        public static Color LightGray => new Color(211, 211, 211);
        public static Color LightPink => new Color(255, 182, 193);
        public static Color LightSalmon => new Color(255, 160, 122);
        public static Color LightSeaGreen => new Color(32, 178, 170);
        public static Color LightSkyBlue => new Color(135, 206, 250);
        public static Color LightSlateGray => new Color(119, 136, 153);
        public static Color LightSteelBlue => new Color(176, 196, 222);
        public static Color LightYellow => new Color(255, 255, 224);
        public static Color Lime => new Color(0, 255, 0);
        public static Color LimeGreen => new Color(50, 205, 50);
        public static Color Linen => new Color(250, 240, 230);
        public static Color Magenta => new Color(255, 0, 255);
        public static Color Maroon => new Color(128, 0, 0);
        public static Color MediumAquamarine => new Color(102, 205, 170);
        public static Color MediumBlue => new Color(0, 0, 205);
        public static Color MediumOrchid => new Color(186, 85, 211);
        public static Color MediumPurple => new Color(147, 112, 219);
        public static Color MediumSeaGreen => new Color(60, 179, 113);
        public static Color MediumSlateBlue => new Color(123, 104, 238);
        public static Color MediumSpringGreen => new Color(0, 250, 154);
        public static Color MediumTurquoise => new Color(72, 209, 204);
        public static Color MediumVioletRed => new Color(199, 21, 133);
        public static Color MidnightBlue => new Color(25, 25, 112);
        public static Color MintCream => new Color(245, 255, 250);
        public static Color MistyRose => new Color(255, 228, 225);
        public static Color Moccasin => new Color(255, 228, 181);
        public static Color NavajoWhite => new Color(255, 222, 173);
        public static Color Navy => new Color(0, 0, 128);
        public static Color OldLace => new Color(253, 245, 230);
        public static Color Olive => new Color(128, 128, 0);
        public static Color OliveDrab => new Color(107, 142, 35);
        public static Color Orange => new Color(255, 165, 0);
        public static Color OrangeRed => new Color(255, 69, 0);
        public static Color Orchid => new Color(218, 112, 214);
        public static Color PaleGoldenrod => new Color(238, 232, 170);
        public static Color PaleGreen => new Color(152, 251, 152);
        public static Color PaleTurquoise => new Color(175, 238, 238);
        public static Color PaleVioletRed => new Color(219, 112, 147);
        public static Color PapayaWhip => new Color(255, 239, 213);
        public static Color PeachPuff => new Color(255, 218, 185);
        public static Color Peru => new Color(205, 133, 63);
        public static Color Pink => new Color(255, 192, 203);
        public static Color Plum => new Color(221, 160, 221);
        public static Color PowderBlue => new Color(176, 224, 230);
        public static Color Purple => new Color(128, 0, 128);
        public static Color Red => new Color(255, 0, 0);
        public static Color RosyBrown => new Color(188, 143, 143);
        public static Color RoyalBlue => new Color(65, 105, 225);
        public static Color SaddleBrown => new Color(139, 69, 19);
        public static Color Salmon => new Color(250, 128, 114);
        public static Color SandyBrown => new Color(244, 164, 96);
        public static Color SeaGreen => new Color(46, 139, 87);
        public static Color SeaShell => new Color(255, 245, 238);
        public static Color Sienna => new Color(160, 82, 45);
        public static Color Silver => new Color(192, 192, 192);
        public static Color SkyBlue => new Color(135, 206, 235);
        public static Color SlateBlue => new Color(106, 90, 205);
        public static Color SlateGray => new Color(112, 128, 144);
        public static Color Snow => new Color(255, 250, 250);
        public static Color SpringGreen => new Color(0, 255, 127);
        public static Color SteelBlue => new Color(70, 130, 180);
        public static Color Tan => new Color(210, 180, 140);
        public static Color Teal => new Color(0, 128, 128);
        public static Color Thistle => new Color(216, 191, 216);
        public static Color Tomato => new Color(255, 99, 71);
        public static Color Turquoise => new Color(64, 224, 208);
        public static Color Violet => new Color(238, 130, 238);
        public static Color Wheat => new Color(245, 222, 179);
        public static Color White => new Color(255, 255, 255);
        public static Color WhiteSmoke => new Color(245, 245, 245);
        public static Color Yellow => new Color(255, 255, 0);
        public static Color YellowGreen => new Color(154, 205, 50);
        public static bool operator ==(Color a, Color b) => a.argb == b.argb;
        public static bool operator !=(Color a, Color b) => a.argb != b.argb;
        public bool Equals(Color o) => argb == o.argb;
        public override bool Equals(object o) => o is Color c && c.argb == argb;
        public override int GetHashCode() => argb.GetHashCode();
    }

    public enum SpriteBlendMode { None, AlphaBlend, Additive }
    public enum SpriteSortMode { Immediate, Texture, Deferred, BackToFront, FrontToBack }
    public enum SaveStateMode { None, SaveState }
    [Flags] public enum SpriteEffects { None = 0, FlipHorizontally = 1, FlipVertically = 0x100 }   // (2 in XNA 4.0: see Add)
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
        public void Clear(Microsoft.Xna.Framework.Color c) => Host.Clear(c.R / 255f, c.G / 255f, c.B / 255f, c.A / 255f);
        public void Clear(ClearOptions options, Microsoft.Xna.Framework.Color c, float depth, int stencil) { if ((options & ClearOptions.Target) != 0) Clear(c); }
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
        // XNA 4.0's: an empty one, for SetData
        public Texture2D(GraphicsDevice device, int width, int height) : this(device, width, height, false, 0) { }
        public Texture2D(GraphicsDevice device, int width, int height, bool mipMap, SurfaceFormat format) : this(device, width, height, new byte[checked(width * height * 4)])
        { if ((int)format != 0) throw new NotSupportedException("PocketKiln can't make pictures of this kind (" + (int)format + ") yet."); }
        public Rectangle Bounds => new Rectangle(0, 0, Width, Height);
        public unsafe void SetData<T>(T[] data) where T : struct
        {
            if (data == null) throw new ArgumentNullException(nameof(data));
            var rgba = new byte[Width * Height * 4];
            if (data is Microsoft.Xna.Framework.Color[] c4) { for (int i = 0; i < c4.Length && i * 4 < rgba.Length; i++) BitConverter.TryWriteBytes(rgba.AsSpan(i * 4), c4[i].Rgba); }
            else if (data is Color[] c3) { for (int i = 0; i < c3.Length && i * 4 < rgba.Length; i++) BitConverter.TryWriteBytes(rgba.AsSpan(i * 4), c3[i].Rgba); }
            else throw new NotSupportedException("PocketKiln can't make a picture from " + typeof(T).Name + "s yet.");
            uint old = gl;
            fixed (byte* p = rgba) gl = Host.TexCreate(p, Width, Height);
            if (old != 0) Host.TexDelete(old);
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
        int blend; SpriteSortMode sort; bool on, turned; Matrix m;

        public SpriteBatch(GraphicsDevice device) { GraphicsDevice = device ?? throw new ArgumentNullException(nameof(device)); }
        public void Begin() => Begin(SpriteBlendMode.AlphaBlend, SpriteSortMode.Deferred, SaveStateMode.None);
        public void Begin(SpriteBlendMode blend) => Begin(blend, SpriteSortMode.Deferred, SaveStateMode.None);
        public void Begin(SpriteBlendMode blend, SpriteSortMode sort, SaveStateMode save)
        {
            if (on) throw new InvalidOperationException("Begin can't be called again until End has been called.");
            on = true; this.blend = (int)blend; this.sort = sort; turned = false;
        }
        // XNA 4.0's: its own numbers for the orders, and a blend state
        public void Begin(SpriteSortMode sort, BlendState state) => Begin4(sort, state, Matrix.Identity);
        public void Begin(SpriteSortMode sort, BlendState state, SamplerState sampler, DepthStencilState depth, RasterizerState raster) => Begin4(sort, state, Matrix.Identity);
        public void Begin(SpriteSortMode sort, BlendState state, SamplerState sampler, DepthStencilState depth, RasterizerState raster, Effect effect) => Begin(sort, state, sampler, depth, raster, effect, Matrix.Identity);
        public void Begin(SpriteSortMode sort, BlendState state, SamplerState sampler, DepthStencilState depth, RasterizerState raster, Effect effect, Matrix by)
        {
            if (effect != null) throw new NotSupportedException("PocketKiln can't draw sprites with a game's own effect yet.");
            Begin4(sort, state, by);
        }
        void Begin4(SpriteSortMode sort4, BlendState state, Matrix by)
        {
            var sort = (int)sort4 switch { 0 => SpriteSortMode.Deferred, 1 => SpriteSortMode.Immediate, 2 => SpriteSortMode.Texture, 3 => SpriteSortMode.BackToFront, _ => SpriteSortMode.FrontToBack };
            Begin(SpriteBlendMode.None, sort, SaveStateMode.None);
            blend = (state ?? BlendState.AlphaBlend).how; m = by; turned = by != Matrix.Identity;
        }
        public void End()
        {
            if (!on) throw new InvalidOperationException("Begin must be called before End.");
            Flush();
            on = false;
        }

        public void Draw(Texture2D t, Vector2 at, Color c) => Add(t, at.X, at.Y, t.Width, t.Height, null, c.Rgba, 0, default, 0, 0);
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Color c)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w, h, from, c.Rgba, 0, default, 0, 0); }
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Color c, float turn, Vector2 origin, float scale, SpriteEffects fx, float depth)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w * scale, h * scale, from, c.Rgba, turn, origin, fx, depth); }
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Color c, float turn, Vector2 origin, Vector2 scale, SpriteEffects fx, float depth)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w * scale.X, h * scale.Y, from, c.Rgba, turn, origin, fx, depth); }
        public void Draw(Texture2D t, Rectangle to, Color c) => Add(t, to.X, to.Y, to.Width, to.Height, null, c.Rgba, 0, default, 0, 0);
        public void Draw(Texture2D t, Rectangle to, Rectangle? from, Color c) => Add(t, to.X, to.Y, to.Width, to.Height, from, c.Rgba, 0, default, 0, 0);
        public void Draw(Texture2D t, Rectangle to, Rectangle? from, Color c, float turn, Vector2 origin, SpriteEffects fx, float depth)
            => Add(t, to.X, to.Y, to.Width, to.Height, from, c.Rgba, turn, origin, fx, depth);
        // (and with XNA 4.0's colours)
        public void Draw(Texture2D t, Vector2 at, Microsoft.Xna.Framework.Color c) => Add(t, at.X, at.Y, t.Width, t.Height, null, c.Rgba, 0, default, 0, 0);
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Microsoft.Xna.Framework.Color c)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w, h, from, c.Rgba, 0, default, 0, 0); }
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Microsoft.Xna.Framework.Color c, float turn, Vector2 origin, float scale, SpriteEffects fx, float depth)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w * scale, h * scale, from, c.Rgba, turn, origin, fx, depth); }
        public void Draw(Texture2D t, Vector2 at, Rectangle? from, Microsoft.Xna.Framework.Color c, float turn, Vector2 origin, Vector2 scale, SpriteEffects fx, float depth)
        { Size(t, from, out float w, out float h); Add(t, at.X, at.Y, w * scale.X, h * scale.Y, from, c.Rgba, turn, origin, fx, depth); }
        public void Draw(Texture2D t, Rectangle to, Microsoft.Xna.Framework.Color c) => Add(t, to.X, to.Y, to.Width, to.Height, null, c.Rgba, 0, default, 0, 0);
        public void Draw(Texture2D t, Rectangle to, Rectangle? from, Microsoft.Xna.Framework.Color c) => Add(t, to.X, to.Y, to.Width, to.Height, from, c.Rgba, 0, default, 0, 0);
        public void Draw(Texture2D t, Rectangle to, Rectangle? from, Microsoft.Xna.Framework.Color c, float turn, Vector2 origin, SpriteEffects fx, float depth)
            => Add(t, to.X, to.Y, to.Width, to.Height, from, c.Rgba, turn, origin, fx, depth);
        public void DrawString(SpriteFont f, string text, Vector2 at, Color c) => f.Draw(this, text, at, c.Rgba, 0, default, new Vector2(1), 0, 0);
        public void DrawString(SpriteFont f, string text, Vector2 at, Color c, float turn, Vector2 origin, float scale, SpriteEffects fx, float depth) => f.Draw(this, text, at, c.Rgba, turn, origin, new Vector2(scale), fx, depth);
        public void DrawString(SpriteFont f, string text, Vector2 at, Color c, float turn, Vector2 origin, Vector2 scale, SpriteEffects fx, float depth) => f.Draw(this, text, at, c.Rgba, turn, origin, scale, fx, depth);
        public void DrawString(SpriteFont f, string text, Vector2 at, Microsoft.Xna.Framework.Color c) => f.Draw(this, text, at, c.Rgba, 0, default, new Vector2(1), 0, 0);
        public void DrawString(SpriteFont f, string text, Vector2 at, Microsoft.Xna.Framework.Color c, float turn, Vector2 origin, float scale, SpriteEffects fx, float depth) => f.Draw(this, text, at, c.Rgba, turn, origin, new Vector2(scale), fx, depth);
        public void DrawString(SpriteFont f, string text, Vector2 at, Microsoft.Xna.Framework.Color c, float turn, Vector2 origin, Vector2 scale, SpriteEffects fx, float depth) => f.Draw(this, text, at, c.Rgba, turn, origin, scale, fx, depth);

        static void Size(Texture2D t, Rectangle? from, out float w, out float h)
        {
            if (t == null) throw new ArgumentNullException("texture");
            w = from?.Width ?? t.Width; h = from?.Height ?? t.Height;
        }

        internal void Add(Texture2D t, float x, float y, float w, float h, Rectangle? from, uint k, float turn, Vector2 origin, SpriteEffects fx, float depth)
        {
            if (t == null) throw new ArgumentNullException("texture");
            if (!on) throw new InvalidOperationException("Begin must be called before Draw.");
            var s = from ?? new Rectangle(0, 0, t.Width, t.Height);
            float ox = s.Width == 0 ? 0 : origin.X * w / s.Width, oy = s.Height == 0 ? 0 : origin.Y * h / s.Height;
            float u0 = (float)s.X / t.Width, v0 = (float)s.Y / t.Height, u1 = (float)s.Right / t.Width, v1 = (float)s.Bottom / t.Height;
            if ((fx & SpriteEffects.FlipHorizontally) != 0) (u0, u1) = (u1, u0);
            if (((int)fx & 0x102) != 0) (v0, v1) = (v1, v0);
            int at = items.Count * 4;
            if (at + 4 > vs.Length) Array.Resize(ref vs, vs.Length * 2);
            float cos = 1, sin = 0;
            if (turn != 0) { cos = (float)Math.Cos(turn); sin = (float)Math.Sin(turn); }
            for (int i = 0; i < 4; i++)
            {
                float px = ((i & 1) != 0 ? w : 0) - ox, py = ((i & 2) != 0 ? h : 0) - oy;
                float qx = x + px * cos - py * sin, qy = y + px * sin + py * cos;
                if (turned) (qx, qy) = (qx * m.M11 + qy * m.M21 + m.M41, qx * m.M12 + qy * m.M22 + m.M42);
                vs[at + i] = new V { x = qx, y = qy, u = (i & 1) != 0 ? u1 : u0, v = (i & 2) != 0 ? v1 : v0, c = k };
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
                    Host.Quads(items[i].t.gl, p + i * 4, n - i, blend);
                    i = n;
                }
            items.Clear();
        }
    }

    // ---- XNA 4.0's states: what sprites need of them
    public enum Blend { One, Zero, SourceColor, InverseSourceColor, SourceAlpha, InverseSourceAlpha, DestinationColor, InverseDestinationColor, DestinationAlpha, InverseDestinationAlpha, BlendFactor, InverseBlendFactor, SourceAlphaSaturation }
    public class BlendState : GraphicsResource
    {
        internal int how;   // as Host.Quads has it
        internal BlendState(int how, string name) { this.how = how; Name = "BlendState." + name; }
        public static readonly BlendState Opaque = new BlendState(0, "Opaque");
        public static readonly BlendState NonPremultiplied = new BlendState(1, "NonPremultiplied");
        public static readonly BlendState Additive = new BlendState(2, "Additive");
        public static readonly BlendState AlphaBlend = new BlendState(3, "AlphaBlend");   // (colours multiplied by their alpha already)
    }
    public class SamplerState : GraphicsResource
    {
        public static readonly SamplerState PointWrap = new SamplerState(), PointClamp = new SamplerState(), LinearWrap = new SamplerState(),
            LinearClamp = new SamplerState(), AnisotropicWrap = new SamplerState(), AnisotropicClamp = new SamplerState();
    }
    public class DepthStencilState : GraphicsResource { public static readonly DepthStencilState Default = new DepthStencilState(), DepthRead = new DepthStencilState(), None = new DepthStencilState(); }
    public class RasterizerState : GraphicsResource { public static readonly RasterizerState CullNone = new RasterizerState(), CullClockwise = new RasterizerState(), CullCounterClockwise = new RasterizerState(); }
    public class Effect : GraphicsResource { internal Effect() { } }

    public sealed class SpriteFont
    {
        internal struct Glyph { public Rectangle from, crop; public Vector3 kern; }
        readonly Texture2D picture; readonly Dictionary<char, Glyph> glyphs = new Dictionary<char, Glyph>();
        internal SpriteFont(Texture2D picture, List<Rectangle> from, List<Rectangle> crop, List<char> letters, int line, float spacing, List<Vector3> kern, char? other)
        {
            this.picture = picture; LineSpacing = line; Spacing = spacing; DefaultCharacter = other;
            Characters = letters.AsReadOnly();
            for (int i = 0; i < letters.Count; i++) glyphs[letters[i]] = new Glyph { from = from[i], crop = crop[i], kern = kern[i] };
        }
        public System.Collections.ObjectModel.ReadOnlyCollection<char> Characters { get; }
        public char? DefaultCharacter { get; set; }
        public int LineSpacing { get; set; }
        public float Spacing { get; set; }
        Glyph Find(char c) => glyphs.TryGetValue(c, out var g) || DefaultCharacter is char d && glyphs.TryGetValue(d, out g) ? g
            : throw new ArgumentException("The font has no '" + c + "'.");
        public Vector2 MeasureString(System.Text.StringBuilder text) => MeasureString(text.ToString());
        public Vector2 MeasureString(string text) => Go(text, null);
        Vector2 Go(string text, Action<Glyph, float, float> each)
        {
            if (text == null) throw new ArgumentNullException(nameof(text));
            if (text.Length == 0) return default;
            float x = 0, y = 0, wide = 0, tall = LineSpacing; bool first = true;
            foreach (char c in text)
            {
                if (c == '\r') continue;
                if (c == '\n') { x = 0; y += LineSpacing; tall = LineSpacing; first = true; continue; }
                var g = Find(c);
                x += first ? Math.Max(g.kern.X, 0) : Spacing + g.kern.X;
                first = false;
                each?.Invoke(g, x + g.crop.X, y + g.crop.Y);
                x += g.kern.Y;
                wide = Math.Max(wide, x + Math.Max(g.kern.Z, 0));
                x += g.kern.Z;
                tall = Math.Max(tall, g.crop.Height);
            }
            return new Vector2(wide, y + tall);
        }
        internal void Draw(SpriteBatch b, string text, Vector2 at, uint colour, float turn, Vector2 origin, Vector2 scale, SpriteEffects fx, float depth)
        {
            var all = fx != 0 ? MeasureString(text) : default;
            Go(text, (g, x, y) =>
            {
                if (g.from.Width == 0 || g.from.Height == 0) return;
                if ((fx & SpriteEffects.FlipHorizontally) != 0) x = all.X - x - g.from.Width;
                if (((int)fx & 0x102) != 0) y = all.Y - y - g.from.Height;
                b.Add(picture, at.X, at.Y, g.from.Width * scale.X, g.from.Height * scale.Y, g.from, colour, turn, new Vector2(origin.X - x, origin.Y - y), fx, depth);
            });
        }
    }
}
