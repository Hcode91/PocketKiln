// The value types XNA 4.0 has that the 2D side of 3.1 games doesn't ask for: vectors of three and four, matrices, and
// XNA 4.0's own Color (in another namespace than 3.1's, and packed the other way round). SPDX-License-Identifier: MIT
using System;
using Microsoft.Xna.Framework.Graphics;

namespace Microsoft.Xna.Framework
{
    [Serializable]
    public struct Vector3 : IEquatable<Vector3>
    {
        public float X, Y, Z;
        public Vector3(float x, float y, float z) { X = x; Y = y; Z = z; }
        public Vector3(float value) { X = Y = Z = value; }
        public Vector3(Vector2 v, float z) { X = v.X; Y = v.Y; Z = z; }
        public static Vector3 Zero => default;
        public static Vector3 One => new Vector3(1);
        public static Vector3 UnitX => new Vector3(1, 0, 0);
        public static Vector3 UnitY => new Vector3(0, 1, 0);
        public static Vector3 UnitZ => new Vector3(0, 0, 1);
        public static Vector3 Up => new Vector3(0, 1, 0);
        public static Vector3 Down => new Vector3(0, -1, 0);
        public static Vector3 Right => new Vector3(1, 0, 0);
        public static Vector3 Left => new Vector3(-1, 0, 0);
        public static Vector3 Forward => new Vector3(0, 0, -1);
        public static Vector3 Backward => new Vector3(0, 0, 1);
        public float Length() => (float)Math.Sqrt(LengthSquared());
        public float LengthSquared() => X * X + Y * Y + Z * Z;
        public void Normalize() { float k = 1f / Length(); X *= k; Y *= k; Z *= k; }
        public static Vector3 Normalize(Vector3 v) { v.Normalize(); return v; }
        public static float Dot(Vector3 a, Vector3 b) => a.X * b.X + a.Y * b.Y + a.Z * b.Z;
        public static Vector3 Cross(Vector3 a, Vector3 b) => new Vector3(a.Y * b.Z - a.Z * b.Y, a.Z * b.X - a.X * b.Z, a.X * b.Y - a.Y * b.X);
        public static float Distance(Vector3 a, Vector3 b) => (a - b).Length();
        public static float DistanceSquared(Vector3 a, Vector3 b) => (a - b).LengthSquared();
        public static Vector3 Lerp(Vector3 a, Vector3 b, float t) => a + (b - a) * t;
        public static Vector3 Transform(Vector3 v, Matrix m) => new Vector3(
            v.X * m.M11 + v.Y * m.M21 + v.Z * m.M31 + m.M41, v.X * m.M12 + v.Y * m.M22 + v.Z * m.M32 + m.M42, v.X * m.M13 + v.Y * m.M23 + v.Z * m.M33 + m.M43);
        public static Vector3 operator +(Vector3 a, Vector3 b) => new Vector3(a.X + b.X, a.Y + b.Y, a.Z + b.Z);
        public static Vector3 operator -(Vector3 a, Vector3 b) => new Vector3(a.X - b.X, a.Y - b.Y, a.Z - b.Z);
        public static Vector3 operator -(Vector3 a) => new Vector3(-a.X, -a.Y, -a.Z);
        public static Vector3 operator *(Vector3 a, Vector3 b) => new Vector3(a.X * b.X, a.Y * b.Y, a.Z * b.Z);
        public static Vector3 operator *(Vector3 a, float k) => new Vector3(a.X * k, a.Y * k, a.Z * k);
        public static Vector3 operator *(float k, Vector3 a) => a * k;
        public static Vector3 operator /(Vector3 a, float k) => a * (1f / k);
        public static bool operator ==(Vector3 a, Vector3 b) => a.X == b.X && a.Y == b.Y && a.Z == b.Z;
        public static bool operator !=(Vector3 a, Vector3 b) => !(a == b);
        public bool Equals(Vector3 o) => this == o;
        public override bool Equals(object o) => o is Vector3 v && this == v;
        public override int GetHashCode() => X.GetHashCode() + Y.GetHashCode() + Z.GetHashCode();
        public override string ToString() => "{X:" + X + " Y:" + Y + " Z:" + Z + "}";
    }

    [Serializable]
    public struct Vector4 : IEquatable<Vector4>
    {
        public float X, Y, Z, W;
        public Vector4(float x, float y, float z, float w) { X = x; Y = y; Z = z; W = w; }
        public Vector4(Vector2 v, float z, float w) { X = v.X; Y = v.Y; Z = z; W = w; }
        public Vector4(Vector3 v, float w) { X = v.X; Y = v.Y; Z = v.Z; W = w; }
        public Vector4(float value) { X = Y = Z = W = value; }
        public static Vector4 Zero => default;
        public static Vector4 One => new Vector4(1);
        public float LengthSquared() => X * X + Y * Y + Z * Z + W * W;
        public float Length() => (float)Math.Sqrt(LengthSquared());
        public static float Dot(Vector4 a, Vector4 b) => a.X * b.X + a.Y * b.Y + a.Z * b.Z + a.W * b.W;
        public static Vector4 Lerp(Vector4 a, Vector4 b, float t) => a + (b - a) * t;
        public static Vector4 Transform(Vector4 v, Matrix m) => new Vector4(
            v.X * m.M11 + v.Y * m.M21 + v.Z * m.M31 + v.W * m.M41, v.X * m.M12 + v.Y * m.M22 + v.Z * m.M32 + v.W * m.M42,
            v.X * m.M13 + v.Y * m.M23 + v.Z * m.M33 + v.W * m.M43, v.X * m.M14 + v.Y * m.M24 + v.Z * m.M34 + v.W * m.M44);
        public static Vector4 operator +(Vector4 a, Vector4 b) => new Vector4(a.X + b.X, a.Y + b.Y, a.Z + b.Z, a.W + b.W);
        public static Vector4 operator -(Vector4 a, Vector4 b) => new Vector4(a.X - b.X, a.Y - b.Y, a.Z - b.Z, a.W - b.W);
        public static Vector4 operator *(Vector4 a, float k) => new Vector4(a.X * k, a.Y * k, a.Z * k, a.W * k);
        public static bool operator ==(Vector4 a, Vector4 b) => a.X == b.X && a.Y == b.Y && a.Z == b.Z && a.W == b.W;
        public static bool operator !=(Vector4 a, Vector4 b) => !(a == b);
        public bool Equals(Vector4 o) => this == o;
        public override bool Equals(object o) => o is Vector4 v && this == v;
        public override int GetHashCode() => X.GetHashCode() + Y.GetHashCode() + Z.GetHashCode() + W.GetHashCode();
        public override string ToString() => "{X:" + X + " Y:" + Y + " Z:" + Z + " W:" + W + "}";
    }

    /// <summary>Row vectors: a point is transformed by the left matrix of a product first.</summary>
    [Serializable]
    public struct Matrix : IEquatable<Matrix>
    {
        public float M11, M12, M13, M14, M21, M22, M23, M24, M31, M32, M33, M34, M41, M42, M43, M44;
        public Matrix(float m11, float m12, float m13, float m14, float m21, float m22, float m23, float m24,
                      float m31, float m32, float m33, float m34, float m41, float m42, float m43, float m44)
        {
            M11 = m11; M12 = m12; M13 = m13; M14 = m14; M21 = m21; M22 = m22; M23 = m23; M24 = m24;
            M31 = m31; M32 = m32; M33 = m33; M34 = m34; M41 = m41; M42 = m42; M43 = m43; M44 = m44;
        }
        public static Matrix Identity => new Matrix(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);
        public Vector3 Translation { get => new Vector3(M41, M42, M43); set { M41 = value.X; M42 = value.Y; M43 = value.Z; } }
        public static Matrix CreateTranslation(float x, float y, float z) { var m = Identity; m.M41 = x; m.M42 = y; m.M43 = z; return m; }
        public static Matrix CreateTranslation(Vector3 v) => CreateTranslation(v.X, v.Y, v.Z);
        public static Matrix CreateScale(float x, float y, float z) { var m = Identity; m.M11 = x; m.M22 = y; m.M33 = z; return m; }
        public static Matrix CreateScale(Vector3 v) => CreateScale(v.X, v.Y, v.Z);
        public static Matrix CreateScale(float k) => CreateScale(k, k, k);
        public static Matrix CreateRotationX(float a) { float c = (float)Math.Cos(a), s = (float)Math.Sin(a); var m = Identity; m.M22 = c; m.M23 = s; m.M32 = -s; m.M33 = c; return m; }
        public static Matrix CreateRotationY(float a) { float c = (float)Math.Cos(a), s = (float)Math.Sin(a); var m = Identity; m.M11 = c; m.M13 = -s; m.M31 = s; m.M33 = c; return m; }
        public static Matrix CreateRotationZ(float a) { float c = (float)Math.Cos(a), s = (float)Math.Sin(a); var m = Identity; m.M11 = c; m.M12 = s; m.M21 = -s; m.M22 = c; return m; }
        public static Matrix Multiply(Matrix a, Matrix b) => a * b;
        public static Matrix operator *(Matrix a, Matrix b) => new Matrix(
            a.M11 * b.M11 + a.M12 * b.M21 + a.M13 * b.M31 + a.M14 * b.M41, a.M11 * b.M12 + a.M12 * b.M22 + a.M13 * b.M32 + a.M14 * b.M42,
            a.M11 * b.M13 + a.M12 * b.M23 + a.M13 * b.M33 + a.M14 * b.M43, a.M11 * b.M14 + a.M12 * b.M24 + a.M13 * b.M34 + a.M14 * b.M44,
            a.M21 * b.M11 + a.M22 * b.M21 + a.M23 * b.M31 + a.M24 * b.M41, a.M21 * b.M12 + a.M22 * b.M22 + a.M23 * b.M32 + a.M24 * b.M42,
            a.M21 * b.M13 + a.M22 * b.M23 + a.M23 * b.M33 + a.M24 * b.M43, a.M21 * b.M14 + a.M22 * b.M24 + a.M23 * b.M34 + a.M24 * b.M44,
            a.M31 * b.M11 + a.M32 * b.M21 + a.M33 * b.M31 + a.M34 * b.M41, a.M31 * b.M12 + a.M32 * b.M22 + a.M33 * b.M32 + a.M34 * b.M42,
            a.M31 * b.M13 + a.M32 * b.M23 + a.M33 * b.M33 + a.M34 * b.M43, a.M31 * b.M14 + a.M32 * b.M24 + a.M33 * b.M34 + a.M34 * b.M44,
            a.M41 * b.M11 + a.M42 * b.M21 + a.M43 * b.M31 + a.M44 * b.M41, a.M41 * b.M12 + a.M42 * b.M22 + a.M43 * b.M32 + a.M44 * b.M42,
            a.M41 * b.M13 + a.M42 * b.M23 + a.M43 * b.M33 + a.M44 * b.M43, a.M41 * b.M14 + a.M42 * b.M24 + a.M43 * b.M34 + a.M44 * b.M44);
        public static bool operator ==(Matrix a, Matrix b) => a.Equals(b);
        public static bool operator !=(Matrix a, Matrix b) => !a.Equals(b);
        public bool Equals(Matrix o) => M11 == o.M11 && M12 == o.M12 && M13 == o.M13 && M14 == o.M14 && M21 == o.M21 && M22 == o.M22 && M23 == o.M23 && M24 == o.M24
            && M31 == o.M31 && M32 == o.M32 && M33 == o.M33 && M34 == o.M34 && M41 == o.M41 && M42 == o.M42 && M43 == o.M43 && M44 == o.M44;
        public override bool Equals(object o) => o is Matrix m && Equals(m);
        public override int GetHashCode() => M11.GetHashCode() + M12.GetHashCode() + M21.GetHashCode() + M22.GetHashCode() + M41.GetHashCode() + M42.GetHashCode() + M43.GetHashCode();
    }

    /// <summary>XNA 4.0's colour (3.1's is in Microsoft.Xna.Framework.Graphics).</summary>
    [Serializable]
    public struct Color : IEquatable<Color>
    {
        uint abgr;
        static byte To(float f) => (byte)Math.Max(0, Math.Min(255, Math.Round(f * 255)));
        static byte To(int v) => (byte)Math.Max(0, Math.Min(255, v));
        Color(uint packed) { abgr = packed; }
        public Color(int r, int g, int b) : this(r, g, b, 255) { }
        public Color(int r, int g, int b, int a) { abgr = (uint)To(a) << 24 | (uint)To(b) << 16 | (uint)To(g) << 8 | To(r); }
        public Color(float r, float g, float b) : this(To(r), To(g), To(b), 255) { }
        public Color(float r, float g, float b, float a) : this(To(r), To(g), To(b), (int)To(a)) { }
        public Color(Vector3 v) : this(v.X, v.Y, v.Z) { }
        public Color(Vector4 v) : this(v.X, v.Y, v.Z, v.W) { }
        public byte R { get => (byte)abgr; set => abgr = abgr & 0xFFFFFF00 | value; }
        public byte G { get => (byte)(abgr >> 8); set => abgr = abgr & 0xFFFF00FF | (uint)value << 8; }
        public byte B { get => (byte)(abgr >> 16); set => abgr = abgr & 0xFF00FFFF | (uint)value << 16; }
        public byte A { get => (byte)(abgr >> 24); set => abgr = abgr & 0x00FFFFFF | (uint)value << 24; }
        public uint PackedValue { get => abgr; set => abgr = value; }
        internal uint Rgba => abgr;
        public Vector3 ToVector3() => new Vector3(R / 255f, G / 255f, B / 255f);
        public Vector4 ToVector4() => new Vector4(R / 255f, G / 255f, B / 255f, A / 255f);
        public static Color FromNonPremultiplied(int r, int g, int b, int a) => new Color(r * a / 255, g * a / 255, b * a / 255, a);
        public static Color FromNonPremultiplied(Vector4 v) => new Color(v.X * v.W, v.Y * v.W, v.Z * v.W, v.W);
        public static Color Lerp(Color a, Color b, float t)
        {
            int k = (int)(MathHelper.Clamp(t, 0, 1) * 65536 + 0.5f);
            return new Color(a.R + ((b.R - a.R) * k >> 16), a.G + ((b.G - a.G) * k >> 16), a.B + ((b.B - a.B) * k >> 16), a.A + ((b.A - a.A) * k >> 16));
        }
        public static Color Multiply(Color c, float k) => c * k;
        public static Color operator *(Color c, float k) => new Color((int)(c.R * k), (int)(c.G * k), (int)(c.B * k), (int)(c.A * k));
        public static bool operator ==(Color a, Color b) => a.abgr == b.abgr;
        public static bool operator !=(Color a, Color b) => a.abgr != b.abgr;
        public bool Equals(Color o) => abgr == o.abgr;
        public override bool Equals(object o) => o is Color c && c.abgr == abgr;
        public override int GetHashCode() => abgr.GetHashCode();
        public override string ToString() => "{R:" + R + " G:" + G + " B:" + B + " A:" + A + "}";
        public static Color Transparent => new Color(0u);
        public static Color TransparentBlack => new Color(0u);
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
    }
}
