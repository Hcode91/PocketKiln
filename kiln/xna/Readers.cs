// What's inside XNA's content files: typed objects, each read by its reader. The file names the readers it needs, XNA's own
// (here) or the game's. Written from XNA's published description of the format. SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Text;
using Microsoft.Xna.Framework.Graphics;
using Color4 = Microsoft.Xna.Framework.Color;

namespace Microsoft.Xna.Framework.Content
{
    public abstract class ContentTypeReader
    {
        protected ContentTypeReader(Type targetType) { TargetType = targetType; }
        public Type TargetType { get; }
        public virtual int TypeVersion => 0;
        public virtual bool CanDeserializeIntoExistingObject => false;
        protected internal virtual void Initialize(ContentTypeReaderManager manager) { }
        protected internal abstract object Read(ContentReader input, object existingInstance);
    }
    public abstract class ContentTypeReader<T> : ContentTypeReader
    {
        protected ContentTypeReader() : base(typeof(T)) { }
        protected internal override object Read(ContentReader input, object existingInstance) => Read(input, existingInstance is T t ? t : default);
        protected internal abstract T Read(ContentReader input, T existingInstance);
    }

    [AttributeUsage(AttributeTargets.Field | AttributeTargets.Property)]
    public sealed class ContentSerializerAttribute : Attribute
    {
        public ContentSerializerAttribute() { AllowNull = true; }
        public string ElementName { get; set; }
        public bool FlattenContent { get; set; }
        public bool Optional { get; set; }
        public bool AllowNull { get; set; }
        public bool SharedResource { get; set; }
        public string CollectionItemName { get; set; }
        public ContentSerializerAttribute Clone() => (ContentSerializerAttribute)MemberwiseClone();
    }
    [AttributeUsage(AttributeTargets.Field | AttributeTargets.Property)]
    public sealed class ContentSerializerIgnoreAttribute : Attribute { }
    [AttributeUsage(AttributeTargets.Class | AttributeTargets.Struct)]
    public sealed class ContentSerializerRuntimeTypeAttribute : Attribute { public ContentSerializerRuntimeTypeAttribute(string runtimeType) { RuntimeType = runtimeType; } public string RuntimeType { get; } }
    [AttributeUsage(AttributeTargets.Class)]
    public sealed class ContentSerializerCollectionItemNameAttribute : Attribute { public ContentSerializerCollectionItemNameAttribute(string name) { CollectionItemName = name; } public string CollectionItemName { get; } }
    [AttributeUsage(AttributeTargets.Class | AttributeTargets.Struct)]
    public sealed class ContentSerializerTypeVersionAttribute : Attribute { public ContentSerializerTypeVersionAttribute(int version) { TypeVersion = version; } public int TypeVersion { get; } }

    public sealed class ContentTypeReaderManager
    {
        internal ContentTypeReader[] readers;
        static readonly Dictionary<Type, Type> own = new Dictionary<Type, Type>
        {
            [typeof(byte)] = typeof(ByteReader), [typeof(sbyte)] = typeof(SByteReader), [typeof(short)] = typeof(Int16Reader), [typeof(ushort)] = typeof(UInt16Reader),
            [typeof(int)] = typeof(Int32Reader), [typeof(uint)] = typeof(UInt32Reader), [typeof(long)] = typeof(Int64Reader), [typeof(ulong)] = typeof(UInt64Reader),
            [typeof(float)] = typeof(SingleReader), [typeof(double)] = typeof(DoubleReader), [typeof(bool)] = typeof(BooleanReader), [typeof(char)] = typeof(CharReader),
            [typeof(string)] = typeof(StringReader), [typeof(object)] = typeof(ObjectReader), [typeof(decimal)] = typeof(DecimalReader),
            [typeof(TimeSpan)] = typeof(TimeSpanReader), [typeof(DateTime)] = typeof(DateTimeReader),
            [typeof(Vector2)] = typeof(Vector2Reader), [typeof(Vector3)] = typeof(Vector3Reader), [typeof(Vector4)] = typeof(Vector4Reader),
            [typeof(Matrix)] = typeof(MatrixReader), [typeof(Point)] = typeof(PointReader), [typeof(Rectangle)] = typeof(RectangleReader),
            [typeof(Color4)] = typeof(ColorReader), [typeof(Graphics.Color)] = typeof(ColorReader3),
        };

        /// <summary>The reader for a type: one the file has, or XNA's own for it.</summary>
        public ContentTypeReader GetTypeReader(Type target)
        {
            foreach (var r in readers) if (r != null && r.TargetType == target) return r;
            if (target.IsEnum) return Make(typeof(EnumReader<>).MakeGenericType(target));
            if (own.TryGetValue(target, out var t)) return Make(t);
            throw new ContentLoadException("There's no reader for " + target + ".");
        }
        ContentTypeReader Make(Type t) { var r = (ContentTypeReader)Activator.CreateInstance(t, true); r.Initialize(this); return r; }

        static readonly Dictionary<string, Type> found = new Dictionary<string, Type>();
        internal static ContentTypeReader Named(string name, string asset)
        {
            if (!found.TryGetValue(name, out var t))
            {
                // XNA's in PocketKiln's one library, whichever of XNA's the file says; the game's in what it has loaded
                t = Type.GetType(name, Library, (a, n, ignoreCase) => (a ?? typeof(ContentManager).Assembly).GetType(n, false, ignoreCase), false);
                if (name.StartsWith("Microsoft.Xna.Framework.Content.ColorReader") && Colour3) t = typeof(ColorReader3);
                found[name] = t;
            }
            if (t == null || !typeof(ContentTypeReader).IsAssignableFrom(t))
                throw new ContentLoadException("\"" + asset + "\" needs " + name.Split(',')[0] + ", which PocketKiln can't read yet.");
            return (ContentTypeReader)Activator.CreateInstance(t, true);
        }
        internal static bool Colour3;   // (the file being read is XNA 3.1's)
        static Assembly Library(AssemblyName n)
        {
            if (n.Name.StartsWith("Microsoft.Xna.Framework", StringComparison.Ordinal)) return typeof(ContentManager).Assembly;
            if (n.Name == "mscorlib") return typeof(object).Assembly;
            foreach (var a in AppDomain.CurrentDomain.GetAssemblies()) if (string.Equals(a.GetName().Name, n.Name, StringComparison.OrdinalIgnoreCase)) return a;
            try { return Assembly.Load(new AssemblyName(n.Name)); }
            catch (FileNotFoundException)
            {
                string dll = Host.Find(n.Name + ".dll");
                return File.Exists(dll) ? Assembly.LoadFrom(dll) : null;
            }
        }
    }

    public sealed class ContentReader : BinaryReader
    {
        internal readonly bool xbox; internal readonly int version;
        readonly ContentTypeReaderManager manager = new ContentTypeReaderManager();
        readonly List<(int id, Action<object> set)> shared = new List<(int, Action<object>)>();
        internal ContentReader(ContentManager content, Stream body, string asset, bool xbox, int version) : base(body, Encoding.UTF8)
        { ContentManager = content; AssetName = asset; this.xbox = xbox; this.version = version; }
        public ContentManager ContentManager { get; }
        public string AssetName { get; }

        internal object Asset()
        {
            var r = new ContentTypeReader[Read7BitEncodedInt()];
            manager.readers = r;
            ContentTypeReaderManager.Colour3 = version < 5;
            for (int i = 0; i < r.Length; i++) { r[i] = ContentTypeReaderManager.Named(ReadString(), AssetName); ReadInt32(); }
            foreach (var x in r) x.Initialize(manager);
            int more = Read7BitEncodedInt();
            object main = ReadObject<object>();
            var others = new object[more];
            for (int i = 0; i < more; i++) others[i] = ReadObject<object>();
            foreach (var (id, set) in shared) set(others[id - 1]);
            return main;
        }

        public T ReadObject<T>() => ReadObject<T>(default(T));
        public T ReadObject<T>(T existingInstance)
        {
            int k = Read7BitEncodedInt();
            if (k == 0) return default;
            if (k > manager.readers.Length) throw new ContentLoadException("\"" + AssetName + "\" is damaged.");
            return Is<T>(manager.readers[k - 1].Read(this, existingInstance));
        }
        public T ReadObject<T>(ContentTypeReader typeReader) => ReadObject<T>(typeReader, default);
        public T ReadObject<T>(ContentTypeReader typeReader, T existingInstance)
            => typeReader.TargetType.IsValueType ? Is<T>(typeReader.Read(this, existingInstance)) : ReadObject<T>(existingInstance);
        public T ReadRawObject<T>() => ReadRawObject<T>(default(T));
        public T ReadRawObject<T>(T existingInstance) => Is<T>(manager.GetTypeReader(typeof(T)).Read(this, existingInstance));
        public T ReadRawObject<T>(ContentTypeReader typeReader) => ReadRawObject<T>(typeReader, default);
        public T ReadRawObject<T>(ContentTypeReader typeReader, T existingInstance) => Is<T>(typeReader.Read(this, existingInstance));
        T Is<T>(object o) => o == null ? default : o is T t ? t : throw new ContentLoadException("\"" + AssetName + "\" has a " + o.GetType().Name + " where the game wants a " + typeof(T).Name + ".");

        public void ReadSharedResource<T>(Action<T> fixup)
        {
            int k = Read7BitEncodedInt();
            if (k != 0) shared.Add((k, o => fixup(Is<T>(o))));
        }
        public T ReadExternalReference<T>()
        {
            string to = ReadString();
            if (to.Length == 0) return default;
            // relative to this file's folder
            var at = new List<string>((AssetName.Replace('\\', '/')).Split('/'));
            at.RemoveAt(at.Count - 1);
            foreach (var p in to.Replace('\\', '/').Split('/'))
                if (p == "..") { if (at.Count > 0) at.RemoveAt(at.Count - 1); } else if (p != "." && p.Length > 0) at.Add(p);
            return ContentManager.Load<T>(string.Join("/", at));
        }
        public Vector2 ReadVector2() => new Vector2(ReadSingle(), ReadSingle());
        public Vector3 ReadVector3() => new Vector3(ReadSingle(), ReadSingle(), ReadSingle());
        public Vector4 ReadVector4() => new Vector4(ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle());
        public Matrix ReadMatrix() => new Matrix(ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(),
            ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle(), ReadSingle());
        public Color4 ReadColor() => new Color4 { PackedValue = ReadUInt32() };
    }

    // ---- XNA's own readers
    internal sealed class ByteReader : ContentTypeReader<byte> { protected internal override byte Read(ContentReader r, byte x) => r.ReadByte(); }
    internal sealed class SByteReader : ContentTypeReader<sbyte> { protected internal override sbyte Read(ContentReader r, sbyte x) => r.ReadSByte(); }
    internal sealed class Int16Reader : ContentTypeReader<short> { protected internal override short Read(ContentReader r, short x) => r.ReadInt16(); }
    internal sealed class UInt16Reader : ContentTypeReader<ushort> { protected internal override ushort Read(ContentReader r, ushort x) => r.ReadUInt16(); }
    internal sealed class Int32Reader : ContentTypeReader<int> { protected internal override int Read(ContentReader r, int x) => r.ReadInt32(); }
    internal sealed class UInt32Reader : ContentTypeReader<uint> { protected internal override uint Read(ContentReader r, uint x) => r.ReadUInt32(); }
    internal sealed class Int64Reader : ContentTypeReader<long> { protected internal override long Read(ContentReader r, long x) => r.ReadInt64(); }
    internal sealed class UInt64Reader : ContentTypeReader<ulong> { protected internal override ulong Read(ContentReader r, ulong x) => r.ReadUInt64(); }
    internal sealed class SingleReader : ContentTypeReader<float> { protected internal override float Read(ContentReader r, float x) => r.ReadSingle(); }
    internal sealed class DoubleReader : ContentTypeReader<double> { protected internal override double Read(ContentReader r, double x) => r.ReadDouble(); }
    internal sealed class DecimalReader : ContentTypeReader<decimal> { protected internal override decimal Read(ContentReader r, decimal x) => r.ReadDecimal(); }
    internal sealed class BooleanReader : ContentTypeReader<bool> { protected internal override bool Read(ContentReader r, bool x) => r.ReadBoolean(); }
    internal sealed class CharReader : ContentTypeReader<char> { protected internal override char Read(ContentReader r, char x) => r.ReadChar(); }
    internal sealed class StringReader : ContentTypeReader<string> { protected internal override string Read(ContentReader r, string x) => r.ReadString(); }
    internal sealed class ObjectReader : ContentTypeReader { public ObjectReader() : base(typeof(object)) { } protected internal override object Read(ContentReader r, object x) => throw new NotSupportedException(); }
    internal sealed class TimeSpanReader : ContentTypeReader<TimeSpan> { protected internal override TimeSpan Read(ContentReader r, TimeSpan x) => new TimeSpan(r.ReadInt64()); }
    internal sealed class DateTimeReader : ContentTypeReader<DateTime> { protected internal override DateTime Read(ContentReader r, DateTime x) { long v = r.ReadInt64(); return new DateTime(v & 0x3FFFFFFFFFFFFFFF, (DateTimeKind)(v >> 62 & 3)); } }
    internal sealed class Vector2Reader : ContentTypeReader<Vector2> { protected internal override Vector2 Read(ContentReader r, Vector2 x) => r.ReadVector2(); }
    internal sealed class Vector3Reader : ContentTypeReader<Vector3> { protected internal override Vector3 Read(ContentReader r, Vector3 x) => r.ReadVector3(); }
    internal sealed class Vector4Reader : ContentTypeReader<Vector4> { protected internal override Vector4 Read(ContentReader r, Vector4 x) => r.ReadVector4(); }
    internal sealed class MatrixReader : ContentTypeReader<Matrix> { protected internal override Matrix Read(ContentReader r, Matrix x) => r.ReadMatrix(); }
    internal sealed class PointReader : ContentTypeReader<Point> { protected internal override Point Read(ContentReader r, Point x) => new Point(r.ReadInt32(), r.ReadInt32()); }
    internal sealed class RectangleReader : ContentTypeReader<Rectangle> { protected internal override Rectangle Read(ContentReader r, Rectangle x) => new Rectangle(r.ReadInt32(), r.ReadInt32(), r.ReadInt32(), r.ReadInt32()); }
    internal sealed class ColorReader : ContentTypeReader<Color4> { protected internal override Color4 Read(ContentReader r, Color4 x) => r.ReadColor(); }
    internal sealed class ColorReader3 : ContentTypeReader<Graphics.Color> { protected internal override Graphics.Color Read(ContentReader r, Graphics.Color x) => new Graphics.Color { PackedValue = r.ReadUInt32() }; }

    internal sealed class EnumReader<T> : ContentTypeReader<T>
    {
        ContentTypeReader number;
        protected internal override void Initialize(ContentTypeReaderManager m) => number = m.GetTypeReader(Enum.GetUnderlyingType(typeof(T)));
        protected internal override T Read(ContentReader r, T x) => (T)Enum.ToObject(typeof(T), number.Read(r, null));
    }
    internal sealed class NullableReader<T> : ContentTypeReader<T?> where T : struct
    {
        ContentTypeReader of;
        protected internal override void Initialize(ContentTypeReaderManager m) => of = m.GetTypeReader(typeof(T));
        protected internal override T? Read(ContentReader r, T? x) => r.ReadBoolean() ? r.ReadRawObject<T>(of) : null;
    }
    internal sealed class ArrayReader<T> : ContentTypeReader<T[]>
    {
        ContentTypeReader of;
        protected internal override void Initialize(ContentTypeReaderManager m) => of = m.GetTypeReader(typeof(T));
        protected internal override T[] Read(ContentReader r, T[] x)
        { var a = new T[r.ReadInt32()]; for (int i = 0; i < a.Length; i++) a[i] = r.ReadObject<T>(of); return a; }
    }
    internal sealed class ListReader<T> : ContentTypeReader<List<T>>
    {
        ContentTypeReader of;
        public override bool CanDeserializeIntoExistingObject => true;
        protected internal override void Initialize(ContentTypeReaderManager m) => of = m.GetTypeReader(typeof(T));
        protected internal override List<T> Read(ContentReader r, List<T> x)
        { int n = r.ReadInt32(); x ??= new List<T>(n); while (n-- > 0) x.Add(r.ReadObject<T>(of)); return x; }
    }
    internal sealed class DictionaryReader<K, V> : ContentTypeReader<Dictionary<K, V>>
    {
        ContentTypeReader key, value;
        public override bool CanDeserializeIntoExistingObject => true;
        protected internal override void Initialize(ContentTypeReaderManager m) { key = m.GetTypeReader(typeof(K)); value = m.GetTypeReader(typeof(V)); }
        protected internal override Dictionary<K, V> Read(ContentReader r, Dictionary<K, V> x)
        { int n = r.ReadInt32(); x ??= new Dictionary<K, V>(n); while (n-- > 0) { K k = r.ReadObject<K>(key); x.Add(k, r.ReadObject<V>(value)); } return x; }
    }
    internal sealed class ExternalReferenceReader : ContentTypeReader { public ExternalReferenceReader() : base(null) { } protected internal override object Read(ContentReader r, object x) => r.ReadExternalReference<object>(); }

    internal sealed class Texture2DReader : ContentTypeReader<Texture2D> { protected internal override Texture2D Read(ContentReader r, Texture2D x) => r.ContentManager.Picture(r); }
    internal sealed class TextureReader : ContentTypeReader<Texture> { protected internal override Texture Read(ContentReader r, Texture x) => throw new NotSupportedException(); }
    internal sealed class SpriteFontReader : ContentTypeReader<SpriteFont>
    {
        protected internal override SpriteFont Read(ContentReader r, SpriteFont x)
        {
            var picture = r.ReadObject<Texture2D>();
            var from = r.ReadObject<List<Rectangle>>(); var crop = r.ReadObject<List<Rectangle>>(); var letters = r.ReadObject<List<char>>();
            int line = r.ReadInt32(); float spacing = r.ReadSingle();
            var kern = r.ReadObject<List<Vector3>>();
            return new SpriteFont(picture, from, crop, letters, line, spacing, kern, r.ReadBoolean() ? r.ReadChar() : null);
        }
    }

    /// <summary>For a type without a reader of its own: its base type's values, then its properties, then its fields.</summary>
    internal sealed class ReflectiveReader<T> : ContentTypeReader
    {
        public ReflectiveReader() : base(typeof(T)) { }
        ContentTypeReader parent;
        readonly List<(ContentTypeReader reader, bool shared, Func<object, object> get, Action<object, object> set, Type type)> parts = new List<(ContentTypeReader, bool, Func<object, object>, Action<object, object>, Type)>();
        public override bool CanDeserializeIntoExistingObject => typeof(T).IsClass;
        protected internal override void Initialize(ContentTypeReaderManager m)
        {
            var up = typeof(T).BaseType;
            if (up != null && up != typeof(object) && up != typeof(ValueType)) parent = m.GetTypeReader(up);
            const BindingFlags all = BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.DeclaredOnly;
            foreach (var p in typeof(T).GetProperties(all))
            {
                if (!p.CanRead || p.GetIndexParameters().Length > 0) continue;
                var get = p.GetGetMethod(true); var set = p.GetSetMethod(true);
                if (get.GetBaseDefinition() != get) continue;   // the base type's
                if (!Wanted(p, get.IsPublic && (set == null || set.IsPublic), out bool shared)) continue;
                var reader = shared ? null : m.GetTypeReader(p.PropertyType);
                if (set == null && !(reader?.CanDeserializeIntoExistingObject ?? false)) continue;
                parts.Add((reader, shared, o => p.GetValue(o), set == null ? null : (o, v) => p.SetValue(o, v), p.PropertyType));
            }
            foreach (var f in typeof(T).GetFields(all))
            {
                if (f.IsDefined(typeof(CompilerGeneratedAttribute), false) || !Wanted(f, f.IsPublic && !f.IsInitOnly, out bool shared)) continue;
                parts.Add((shared ? null : m.GetTypeReader(f.FieldType), shared, o => f.GetValue(o), (o, v) => f.SetValue(o, v), f.FieldType));
            }
        }
        static bool Wanted(MemberInfo m, bool open, out bool shared)
        {
            shared = false;
            if (m.IsDefined(typeof(ContentSerializerIgnoreAttribute), false)) return false;
            var a = (ContentSerializerAttribute)Attribute.GetCustomAttribute(m, typeof(ContentSerializerAttribute));
            shared = a?.SharedResource ?? false;
            return open || a != null;
        }
        protected internal override object Read(ContentReader r, object existing)
        {
            object o = existing ?? Activator.CreateInstance(typeof(T), true);
            parent?.Read(r, o);
            foreach (var p in parts)
            {
                if (p.shared) { r.ReadSharedResource<object>(v => p.set(o, v)); continue; }
                object old = p.reader.CanDeserializeIntoExistingObject ? p.get(o) : null;
                object got = p.type.IsValueType ? p.reader.Read(r, null) : r.ReadObject<object>(old);
                if (p.set != null) p.set(o, got);
            }
            return o;
        }
    }
}
