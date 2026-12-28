// What an Xbox 360 game asks of the console: who's signed in, where to save, whether it's the trial. There's one player,
// always signed in, and one storage device: the game's save folder. SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.IO;
using System.Threading;
using Microsoft.Xna.Framework.GamerServices;
using Microsoft.Xna.Framework.Storage;

namespace Microsoft.Xna.Framework.GamerServices
{
    public class Gamer
    {
        internal Gamer() { }
        public string Gamertag => "Player";
        public object Tag { get; set; }
        public static SignedInGamerCollection SignedInGamers { get; } = new SignedInGamerCollection();
        public override string ToString() => Gamertag;
    }
    public sealed class SignedInGamer : Gamer
    {
        public PlayerIndex PlayerIndex => PlayerIndex.One;
        public bool IsGuest => false;
        public bool IsSignedInToLive => false;
        public GamerPrivileges Privileges { get; } = new GamerPrivileges();
    }
    public sealed class GamerPrivileges
    {
        internal GamerPrivileges() { }
        public bool AllowOnlineSessions => false;
        public bool AllowPremiumContent => false;
        public bool AllowPurchaseContent => false;
        public bool AllowTradeContent => false;
    }
    public class GamerCollection<T> : ReadOnlyCollection<T> where T : Gamer { internal GamerCollection(IList<T> l) : base(l) { } }
    public sealed class SignedInGamerCollection : GamerCollection<SignedInGamer>
    {
        internal SignedInGamerCollection() : base(new[] { new SignedInGamer() }) { }
        // (any of the four: a game that looks at the other pads mustn't be told to show the sign-in screen for them)
        public SignedInGamer this[PlayerIndex index] => base[0];
    }
    public class GamerServicesComponent : GameComponent { public GamerServicesComponent(Game game) : base(game) { } }

    public enum MessageBoxIcon { None, Error, Warning, Alert }
    public static class Guide
    {
        internal sealed class Done : IAsyncResult
        {
            public object AsyncState { get; set; }
            public WaitHandle AsyncWaitHandle { get; } = new ManualResetEvent(true);
            public bool CompletedSynchronously => true;
            public bool IsCompleted => true;
        }
        internal static IAsyncResult Now(AsyncCallback callback, object state) { var d = new Done { AsyncState = state }; callback?.Invoke(d); return d; }
        public static bool IsTrialMode => Host.Trial() != 0 || SimulateTrialMode;
        public static bool SimulateTrialMode { get; set; }
        public static bool IsVisible => false;
        public static bool IsScreenSaverEnabled { get; set; }
        public static void ShowSignIn(int panes, bool onlineOnly) { }
        public static void ShowMarketplace(PlayerIndex player) { }
        public static IAsyncResult BeginShowStorageDeviceSelector(AsyncCallback callback, object state) => Now(callback, state);
        public static IAsyncResult BeginShowStorageDeviceSelector(int bytes, int directories, AsyncCallback callback, object state) => Now(callback, state);
        public static IAsyncResult BeginShowStorageDeviceSelector(PlayerIndex player, AsyncCallback callback, object state) => Now(callback, state);
        public static IAsyncResult BeginShowStorageDeviceSelector(PlayerIndex player, int bytes, int directories, AsyncCallback callback, object state) => Now(callback, state);
        public static StorageDevice EndShowStorageDeviceSelector(IAsyncResult result) => new StorageDevice();
        public static IAsyncResult BeginShowMessageBox(PlayerIndex player, string title, string text, IEnumerable<string> buttons, int focus, MessageBoxIcon icon, AsyncCallback callback, object state) => Now(callback, state);
        public static IAsyncResult BeginShowMessageBox(string title, string text, IEnumerable<string> buttons, int focus, MessageBoxIcon icon, AsyncCallback callback, object state) => Now(callback, state);
        public static int? EndShowMessageBox(IAsyncResult result) => 0;
    }
}
namespace Microsoft.Xna.Framework.Storage
{
    public sealed class StorageDevice
    {
        internal StorageDevice() { }
        public bool IsConnected => true;
        public long FreeSpace => 1L << 30;
        public long TotalSpace => 1L << 32;
        public StorageContainer OpenContainer(string titleName) => new StorageContainer(this, titleName);
        // XNA 4.0 asks for the device here (3.1 asks the Guide), and opens a container in two steps
        public static IAsyncResult BeginShowSelector(AsyncCallback callback, object state) => Guide.Now(callback, state);
        public static IAsyncResult BeginShowSelector(PlayerIndex player, AsyncCallback callback, object state) => Guide.Now(callback, state);
        public static IAsyncResult BeginShowSelector(int bytes, int directories, AsyncCallback callback, object state) => Guide.Now(callback, state);
        public static IAsyncResult BeginShowSelector(PlayerIndex player, int bytes, int directories, AsyncCallback callback, object state) => Guide.Now(callback, state);
        public static StorageDevice EndShowSelector(IAsyncResult result) => new StorageDevice();
        sealed class Opening : IAsyncResult
        {
            public string name;
            public object AsyncState { get; set; }
            public WaitHandle AsyncWaitHandle { get; } = new ManualResetEvent(true);
            public bool CompletedSynchronously => true;
            public bool IsCompleted => true;
        }
        public IAsyncResult BeginOpenContainer(string displayName, AsyncCallback callback, object state)
        { var o = new Opening { name = displayName, AsyncState = state }; callback?.Invoke(o); return o; }
        public StorageContainer EndOpenContainer(IAsyncResult result) => new StorageContainer(this, ((Opening)result).name);
    }
    public sealed class StorageContainer : IDisposable
    {
        internal StorageContainer(StorageDevice device, string name)
        {
            StorageDevice = device; TitleName = name;
            foreach (char c in System.IO.Path.GetInvalidFileNameChars()) name = name.Replace(c, '_');
            Path = System.IO.Path.Combine(Host.SaveDir(), name);
            Directory.CreateDirectory(Path);
        }
        public static string TitleLocation => Host.GameDir();
        public string Path { get; }
        public string TitleName { get; }
        public string DisplayName => TitleName;
        // XNA 4.0's: files by name, inside the container
        string In(string name)
        {
            string p = System.IO.Path.GetFullPath(System.IO.Path.Combine(Path, name.Replace('\\', '/')));
            return p == Path || p.StartsWith(Path + "/", StringComparison.Ordinal) ? p : throw new ArgumentException("\"" + name + "\" isn't a place to save.");
        }
        static string[] Names(string[] full) { for (int i = 0; i < full.Length; i++) full[i] = System.IO.Path.GetFileName(full[i]); return full; }
        public bool FileExists(string file) => File.Exists(In(file));
        public bool DirectoryExists(string directory) => Directory.Exists(In(directory));
        public void CreateDirectory(string directory) => Directory.CreateDirectory(In(directory));
        public void DeleteDirectory(string directory) => Directory.Delete(In(directory));
        public void DeleteFile(string file) => File.Delete(In(file));
        public Stream CreateFile(string file) => File.Create(In(file));
        public Stream OpenFile(string file, FileMode mode) => File.Open(In(file), mode);
        public Stream OpenFile(string file, FileMode mode, FileAccess access) => File.Open(In(file), mode, access);
        public Stream OpenFile(string file, FileMode mode, FileAccess access, FileShare share) => File.Open(In(file), mode, access, share);
        public string[] GetFileNames() => Names(Directory.GetFiles(Path));
        public string[] GetFileNames(string pattern) => Names(Directory.GetFiles(Path, pattern));
        public string[] GetDirectoryNames() => Names(Directory.GetDirectories(Path));
        public string[] GetDirectoryNames(string pattern) => Names(Directory.GetDirectories(Path, pattern));
        public StorageDevice StorageDevice { get; }
        public bool IsDisposed { get; private set; }
        public event EventHandler Disposing;
        public void Dispose() { if (IsDisposed) return; Disposing?.Invoke(this, EventArgs.Empty); IsDisposed = true; }
    }
}
