// XNA's value types. SPDX-License-Identifier: MIT
using System;

namespace Microsoft.Xna.Framework
{
    [Serializable]
    public struct Vector2 : IEquatable<Vector2>
    {
        public float X, Y;
        public Vector2(float x, float y) { X = x; Y = y; }
        public Vector2(float value) { X = Y = value; }
        public static Vector2 Zero => default;
        public static Vector2 One => new Vector2(1, 1);
        public static Vector2 UnitX => new Vector2(1, 0);
        public static Vector2 UnitY => new Vector2(0, 1);
        public float Length() => (float)Math.Sqrt(X * X + Y * Y);
        public float LengthSquared() => X * X + Y * Y;
        public void Normalize() { float k = 1f / Length(); X *= k; Y *= k; }
        public static Vector2 Normalize(Vector2 v) { v.Normalize(); return v; }
        public static float Distance(Vector2 a, Vector2 b) => (a - b).Length();
        public static float DistanceSquared(Vector2 a, Vector2 b) => (a - b).LengthSquared();
        public static float Dot(Vector2 a, Vector2 b) => a.X * b.X + a.Y * b.Y;
        public static Vector2 Lerp(Vector2 a, Vector2 b, float t) => a + (b - a) * t;
        public static Vector2 Min(Vector2 a, Vector2 b) => new Vector2(Math.Min(a.X, b.X), Math.Min(a.Y, b.Y));
        public static Vector2 Max(Vector2 a, Vector2 b) => new Vector2(Math.Max(a.X, b.X), Math.Max(a.Y, b.Y));
        public static Vector2 Clamp(Vector2 v, Vector2 lo, Vector2 hi) => Min(Max(v, lo), hi);
        public static Vector2 Transform(Vector2 v, Matrix m) => new Vector2(v.X * m.M11 + v.Y * m.M21 + m.M41, v.X * m.M12 + v.Y * m.M22 + m.M42);
        public static Vector2 TransformNormal(Vector2 v, Matrix m) => new Vector2(v.X * m.M11 + v.Y * m.M21, v.X * m.M12 + v.Y * m.M22);
        public static Vector2 Add(Vector2 a, Vector2 b) => a + b;
        public static Vector2 Subtract(Vector2 a, Vector2 b) => a - b;
        public static Vector2 Multiply(Vector2 a, float k) => a * k;
        public static Vector2 operator +(Vector2 a, Vector2 b) => new Vector2(a.X + b.X, a.Y + b.Y);
        public static Vector2 operator -(Vector2 a, Vector2 b) => new Vector2(a.X - b.X, a.Y - b.Y);
        public static Vector2 operator -(Vector2 a) => new Vector2(-a.X, -a.Y);
        public static Vector2 operator *(Vector2 a, Vector2 b) => new Vector2(a.X * b.X, a.Y * b.Y);
        public static Vector2 operator *(Vector2 a, float k) => new Vector2(a.X * k, a.Y * k);
        public static Vector2 operator *(float k, Vector2 a) => new Vector2(a.X * k, a.Y * k);
        public static Vector2 operator /(Vector2 a, Vector2 b) => new Vector2(a.X / b.X, a.Y / b.Y);
        public static Vector2 operator /(Vector2 a, float k) => new Vector2(a.X / k, a.Y / k);
        public static bool operator ==(Vector2 a, Vector2 b) => a.X == b.X && a.Y == b.Y;
        public static bool operator !=(Vector2 a, Vector2 b) => !(a == b);
        public bool Equals(Vector2 o) => this == o;
        public override bool Equals(object o) => o is Vector2 v && this == v;
        public override int GetHashCode() => X.GetHashCode() + Y.GetHashCode();
        public override string ToString() => "{X:" + X + " Y:" + Y + "}";
    }

    [Serializable]
    public struct Point : IEquatable<Point>
    {
        public int X, Y;
        public Point(int x, int y) { X = x; Y = y; }
        public static Point Zero => default;
        public static bool operator ==(Point a, Point b) => a.X == b.X && a.Y == b.Y;
        public static bool operator !=(Point a, Point b) => !(a == b);
        public bool Equals(Point o) => this == o;
        public override bool Equals(object o) => o is Point p && this == p;
        public override int GetHashCode() => X.GetHashCode() + Y.GetHashCode();
        public override string ToString() => "{X:" + X + " Y:" + Y + "}";
    }

    [Serializable]
    public struct Rectangle : IEquatable<Rectangle>
    {
        public int X, Y, Width, Height;
        public Rectangle(int x, int y, int width, int height) { X = x; Y = y; Width = width; Height = height; }
        public static Rectangle Empty => default;
        public int Left => X;
        public int Right => X + Width;
        public int Top => Y;
        public int Bottom => Y + Height;
        public Point Center => new Point(X + Width / 2, Y + Height / 2);
        public Point Location { get => new Point(X, Y); set { X = value.X; Y = value.Y; } }
        public bool IsEmpty => Width == 0 && Height == 0 && X == 0 && Y == 0;
        public void Offset(int x, int y) { X += x; Y += y; }
        public void Offset(Point by) { X += by.X; Y += by.Y; }
        public void Inflate(int w, int h) { X -= w; Y -= h; Width += 2 * w; Height += 2 * h; }
        public bool Contains(int x, int y) => X <= x && x < Right && Y <= y && y < Bottom;
        public bool Contains(Point p) => Contains(p.X, p.Y);
        public bool Contains(Rectangle r) => X <= r.X && r.Right <= Right && Y <= r.Y && r.Bottom <= Bottom;
        public bool Intersects(Rectangle r) => r.X < Right && X < r.Right && r.Y < Bottom && Y < r.Bottom;
        public static Rectangle Intersect(Rectangle a, Rectangle b)
        {
            int l = Math.Max(a.X, b.X), t = Math.Max(a.Y, b.Y), r = Math.Min(a.Right, b.Right), u = Math.Min(a.Bottom, b.Bottom);
            return r > l && u > t ? new Rectangle(l, t, r - l, u - t) : Empty;
        }
        public static Rectangle Union(Rectangle a, Rectangle b)
        {
            int l = Math.Min(a.X, b.X), t = Math.Min(a.Y, b.Y);
            return new Rectangle(l, t, Math.Max(a.Right, b.Right) - l, Math.Max(a.Bottom, b.Bottom) - t);
        }
        public static bool operator ==(Rectangle a, Rectangle b) => a.X == b.X && a.Y == b.Y && a.Width == b.Width && a.Height == b.Height;
        public static bool operator !=(Rectangle a, Rectangle b) => !(a == b);
        public bool Equals(Rectangle o) => this == o;
        public override bool Equals(object o) => o is Rectangle r && this == r;
        public override int GetHashCode() => X + Y + Width + Height;
        public override string ToString() => "{X:" + X + " Y:" + Y + " Width:" + Width + " Height:" + Height + "}";
    }

    public static class MathHelper
    {
        public const float Pi = 3.14159274f, TwoPi = 6.28318548f, PiOver2 = 1.57079637f, PiOver4 = 0.7853982f, E = 2.71828175f;
        public static float Clamp(float v, float lo, float hi) { v = v > hi ? hi : v; return v < lo ? lo : v; }
        public static float Lerp(float a, float b, float t) => a + (b - a) * t;
        public static float Min(float a, float b) => Math.Min(a, b);
        public static float Max(float a, float b) => Math.Max(a, b);
        public static float Distance(float a, float b) => Math.Abs(a - b);
        public static float ToRadians(float d) => d * 0.0174532924f;
        public static float ToDegrees(float r) => r * 57.29578f;
        public static float SmoothStep(float a, float b, float t) { t = Clamp(t, 0, 1); return Lerp(a, b, t * t * (3 - 2 * t)); }
        public static float WrapAngle(float a) { a = (float)Math.IEEERemainder(a, 6.2831854820251465); if (a <= -Pi) a += TwoPi; else if (a > Pi) a -= TwoPi; return a; }
    }
}
