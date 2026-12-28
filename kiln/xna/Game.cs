// XNA's Game and what goes with it: the loop, components, services, time. SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Threading;
using Microsoft.Xna.Framework.Content;
using Microsoft.Xna.Framework.Graphics;

namespace Microsoft.Xna.Framework
{
    public class GameTime
    {
        public GameTime() { }
        public GameTime(TimeSpan totalReal, TimeSpan elapsedReal, TimeSpan total, TimeSpan elapsed, bool slow = false)
        { TotalRealTime = totalReal; ElapsedRealTime = elapsedReal; TotalGameTime = total; ElapsedGameTime = elapsed; IsRunningSlowly = slow; }
        public TimeSpan ElapsedGameTime { get; internal set; }
        public TimeSpan TotalGameTime { get; internal set; }
        public TimeSpan ElapsedRealTime { get; internal set; }
        public TimeSpan TotalRealTime { get; internal set; }
        public bool IsRunningSlowly { get; internal set; }
    }

    public interface IGameComponent { void Initialize(); }
    public interface IUpdateable
    {
        bool Enabled { get; }
        int UpdateOrder { get; }
        event EventHandler EnabledChanged;
        event EventHandler UpdateOrderChanged;
        void Update(GameTime gameTime);
    }
    public interface IDrawable
    {
        bool Visible { get; }
        int DrawOrder { get; }
        event EventHandler VisibleChanged;
        event EventHandler DrawOrderChanged;
        void Draw(GameTime gameTime);
    }

    public class GameComponent : IGameComponent, IUpdateable, IDisposable
    {
        bool enabled = true; int order;
        public GameComponent(Game game) { Game = game; }
        public Game Game { get; }
        public bool Enabled { get => enabled; set { if (enabled == value) return; enabled = value; OnEnabledChanged(this, EventArgs.Empty); } }
        public int UpdateOrder { get => order; set { if (order == value) return; order = value; OnUpdateOrderChanged(this, EventArgs.Empty); } }
        public event EventHandler EnabledChanged, UpdateOrderChanged, Disposed;
        protected virtual void OnEnabledChanged(object sender, EventArgs args) => EnabledChanged?.Invoke(this, args);
        protected virtual void OnUpdateOrderChanged(object sender, EventArgs args) => UpdateOrderChanged?.Invoke(this, args);
        public virtual void Initialize() { }
        public virtual void Update(GameTime gameTime) { }
        protected virtual void Dispose(bool disposing) { if (disposing) Disposed?.Invoke(this, EventArgs.Empty); }
        public void Dispose() { Dispose(true); GC.SuppressFinalize(this); }
    }

    public class DrawableGameComponent : GameComponent, IDrawable
    {
        bool visible = true, ready; int order;
        public DrawableGameComponent(Game game) : base(game) { }
        public GraphicsDevice GraphicsDevice => Game.GraphicsDevice;
        public bool Visible { get => visible; set { if (visible == value) return; visible = value; OnVisibleChanged(this, EventArgs.Empty); } }
        public int DrawOrder { get => order; set { if (order == value) return; order = value; OnDrawOrderChanged(this, EventArgs.Empty); } }
        public event EventHandler VisibleChanged, DrawOrderChanged;
        protected virtual void OnVisibleChanged(object sender, EventArgs args) => VisibleChanged?.Invoke(this, args);
        protected virtual void OnDrawOrderChanged(object sender, EventArgs args) => DrawOrderChanged?.Invoke(this, args);
        public override void Initialize() { base.Initialize(); if (!ready) { ready = true; LoadContent(); } }
        protected virtual void LoadContent() { }
        protected virtual void UnloadContent() { }
        public virtual void Draw(GameTime gameTime) { }
    }

    public sealed class GameComponentCollectionEventArgs : EventArgs
    {
        public GameComponentCollectionEventArgs(IGameComponent c) { GameComponent = c; }
        public IGameComponent GameComponent { get; }
    }
    public sealed class GameComponentCollection : Collection<IGameComponent>
    {
        public event EventHandler<GameComponentCollectionEventArgs> ComponentAdded, ComponentRemoved;
        protected override void InsertItem(int index, IGameComponent item)
        { base.InsertItem(index, item); ComponentAdded?.Invoke(this, new GameComponentCollectionEventArgs(item)); }
        protected override void RemoveItem(int index)
        { var c = this[index]; base.RemoveItem(index); ComponentRemoved?.Invoke(this, new GameComponentCollectionEventArgs(c)); }
    }

    public class GameServiceContainer : IServiceProvider
    {
        readonly Dictionary<Type, object> all = new Dictionary<Type, object>();
        public void AddService(Type type, object provider) => all.Add(type, provider);
        public object GetService(Type type) => all.TryGetValue(type, out var o) ? o : null;
        public void RemoveService(Type type) => all.Remove(type);
    }

    public class Game : IDisposable
    {
        ContentManager content;
        bool started, exiting;
        IGraphicsDeviceService device;
        readonly List<IGameComponent> waiting = new List<IGameComponent>();

        public Game()
        {
            Services = new GameServiceContainer();
            Components = new GameComponentCollection();
            Components.ComponentAdded += (s, e) => { if (started) e.GameComponent.Initialize(); else waiting.Add(e.GameComponent); };
            Components.ComponentRemoved += (s, e) => waiting.Remove(e.GameComponent);
            content = new ContentManager(Services);
        }
        public GameServiceContainer Services { get; }
        public GameComponentCollection Components { get; }
        public ContentManager Content { get => content; set => content = value ?? throw new ArgumentNullException(); }
        public GraphicsDevice GraphicsDevice => (device ??= (IGraphicsDeviceService)Services.GetService(typeof(IGraphicsDeviceService)))?.GraphicsDevice
            ?? throw new InvalidOperationException("The game has no graphics device service.");
        public bool IsFixedTimeStep { get; set; } = true;
        public TimeSpan TargetElapsedTime { get; set; } = TimeSpan.FromTicks(166667);
        public TimeSpan InactiveSleepTime { get; set; } = TimeSpan.FromMilliseconds(20);
        public bool IsActive => true;
        public bool IsMouseVisible { get; set; }
        public event EventHandler Activated, Deactivated, Exiting, Disposed;

        protected virtual void Initialize()
        {
            while (waiting.Count > 0) { var c = waiting[0]; waiting.RemoveAt(0); c.Initialize(); }
            if (Services.GetService(typeof(IGraphicsDeviceService)) != null) LoadContent();
        }
        protected virtual void LoadContent() { }
        protected virtual void UnloadContent() { }
        protected virtual void BeginRun() { }
        protected virtual void EndRun() { }
        protected virtual bool BeginDraw() => true;
        protected virtual void EndDraw() => Host.Present();
        protected virtual void OnActivated(object sender, EventArgs args) => Activated?.Invoke(this, args);
        protected virtual void OnDeactivated(object sender, EventArgs args) => Deactivated?.Invoke(this, args);
        protected virtual void OnExiting(object sender, EventArgs args) => Exiting?.Invoke(this, args);
        protected virtual void Update(GameTime gameTime)
        {
            var list = new List<IUpdateable>();
            foreach (var c in Components) if (c is IUpdateable u && u.Enabled) list.Add(u);
            if (list.Count > 1) Order(list, u => u.UpdateOrder);
            foreach (var u in list) u.Update(gameTime);
        }
        protected virtual void Draw(GameTime gameTime)
        {
            var list = new List<IDrawable>();
            foreach (var c in Components) if (c is IDrawable d && d.Visible) list.Add(d);
            if (list.Count > 1) Order(list, d => d.DrawOrder);
            foreach (var d in list) d.Draw(gameTime);
        }
        static void Order<T>(List<T> list, Func<T, int> by)   // keeps the order of equal ones, which List.Sort doesn't
        {
            for (int i = 1; i < list.Count; i++)
                for (int k = i; k > 0 && by(list[k - 1]) > by(list[k]); k--) (list[k - 1], list[k]) = (list[k], list[k - 1]);
        }
        public void Exit() => exiting = true;
        public void ResetElapsedTime() => reset = true;
        public void SuppressDraw() => skipDraw = true;
        bool reset, skipDraw;

        public void Run()
        {
            (Services.GetService(typeof(IGraphicsDeviceManager)) as IGraphicsDeviceManager)?.CreateDevice();
            Initialize();
            started = true;
            BeginRun();
            OnActivated(this, EventArgs.Empty);
            var clock = Stopwatch.StartNew();
            var last = clock.Elapsed; var owed = TimeSpan.Zero; var total = TimeSpan.Zero;
            var t = new GameTime();
            Update(t);
            while (!exiting && Host.Quit() == 0)
            {
                var now = clock.Elapsed; var real = now - last; last = now;
                if (reset) { reset = false; owed = TimeSpan.Zero; real = TimeSpan.Zero; }
                if (real > TimeSpan.FromMilliseconds(250)) real = TimeSpan.FromMilliseconds(250);   // paused, or a long load
                t.ElapsedRealTime = real; t.TotalRealTime = now;
                if (IsFixedTimeStep)
                {
                    owed += real;
                    var step = TargetElapsedTime;
                    if (owed < step)
                    {
                        var wait = step - owed;
                        if (wait > TimeSpan.FromMilliseconds(2)) Thread.Sleep(wait - TimeSpan.FromMilliseconds(1)); else Thread.Yield();
                        continue;
                    }
                    int steps = 0;
                    t.ElapsedGameTime = step;
                    while (owed >= step && !exiting)
                    {
                        owed -= step; total += step; t.TotalGameTime = total;
                        t.IsRunningSlowly = steps > 0;
                        Update(t);
                        Achievements.Check(this);
                        if (++steps == 5) { owed = TimeSpan.Zero; break; }   // too slow to catch up: the game slows down instead
                    }
                    t.ElapsedGameTime = TimeSpan.FromTicks(step.Ticks * steps);
                }
                else { total += real; t.ElapsedGameTime = real; t.TotalGameTime = total; Update(t); Achievements.Check(this); }
                if (exiting) break;
                if (skipDraw) { skipDraw = false; continue; }
                if (BeginDraw()) { Draw(t); EndDraw(); }
            }
            OnExiting(this, EventArgs.Empty);
            EndRun();
            UnloadContent();
        }
        protected virtual void Dispose(bool disposing) { if (disposing) Disposed?.Invoke(this, EventArgs.Empty); }
        public void Dispose() { Dispose(true); GC.SuppressFinalize(this); }
    }

    public interface IGraphicsDeviceManager { bool BeginDraw(); void CreateDevice(); void EndDraw(); }

    public class GraphicsDeviceManager : IGraphicsDeviceService, IGraphicsDeviceManager, IDisposable
    {
        public static readonly int DefaultBackBufferWidth = 800, DefaultBackBufferHeight = 600;
        GraphicsDevice device;
        public GraphicsDeviceManager(Game game)
        {
            if (game == null) throw new ArgumentNullException(nameof(game));
            game.Services.AddService(typeof(IGraphicsDeviceManager), this);
            game.Services.AddService(typeof(IGraphicsDeviceService), this);
        }
        public int PreferredBackBufferWidth { get; set; } = DefaultBackBufferWidth;
        public int PreferredBackBufferHeight { get; set; } = DefaultBackBufferHeight;
        public bool IsFullScreen { get; set; }
        public bool SynchronizeWithVerticalRetrace { get; set; } = true;
        public bool PreferMultiSampling { get; set; }
        public GraphicsDevice GraphicsDevice => device;
        public event EventHandler DeviceCreated, DeviceDisposing, DeviceReset, DeviceResetting;
        public void ApplyChanges()
        {
            if (device == null) { device = new GraphicsDevice(); device.Size(PreferredBackBufferWidth, PreferredBackBufferHeight); DeviceCreated?.Invoke(this, EventArgs.Empty); }
            else
            {
                DeviceResetting?.Invoke(this, EventArgs.Empty);
                device.Size(PreferredBackBufferWidth, PreferredBackBufferHeight);
                DeviceReset?.Invoke(this, EventArgs.Empty);
            }
        }
        public void ToggleFullScreen() => IsFullScreen = !IsFullScreen;
        void IGraphicsDeviceManager.CreateDevice() { if (device == null) ApplyChanges(); }
        bool IGraphicsDeviceManager.BeginDraw() => true;
        void IGraphicsDeviceManager.EndDraw() => Host.Present();
        protected virtual void Dispose(bool disposing) { if (disposing) DeviceDisposing?.Invoke(this, EventArgs.Empty); }
        void IDisposable.Dispose() { Dispose(true); GC.SuppressFinalize(this); }
    }
}
