// XNA's gamepad and keyboard. SPDX-License-Identifier: MIT
using System;

namespace Microsoft.Xna.Framework
{
    public enum PlayerIndex { One, Two, Three, Four }
}
namespace Microsoft.Xna.Framework.Input
{
    public enum ButtonState { Released, Pressed }
    public enum KeyState { Up, Down }
    [Flags]
    public enum Buttons
    {
        DPadUp = 1, DPadDown = 2, DPadLeft = 4, DPadRight = 8, Start = 0x10, Back = 0x20, LeftStick = 0x40, RightStick = 0x80,
        LeftShoulder = 0x100, RightShoulder = 0x200, BigButton = 0x800, A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000,
        LeftThumbstickLeft = 0x200000, RightTrigger = 0x400000, LeftTrigger = 0x800000, RightThumbstickUp = 0x1000000,
        RightThumbstickDown = 0x2000000, RightThumbstickRight = 0x4000000, RightThumbstickLeft = 0x8000000,
        LeftThumbstickUp = 0x10000000, LeftThumbstickDown = 0x20000000, LeftThumbstickRight = 0x40000000,
    }
    public enum GamePadDeadZone { None, IndependentAxes, Circular }

    public struct GamePadButtons
    {
        readonly Buttons b;
        public GamePadButtons(Buttons buttons) { b = buttons; }
        ButtonState Is(Buttons k) => (b & k) != 0 ? ButtonState.Pressed : ButtonState.Released;
        public ButtonState A => Is(Buttons.A);
        public ButtonState B => Is(Buttons.B);
        public ButtonState X => Is(Buttons.X);
        public ButtonState Y => Is(Buttons.Y);
        public ButtonState Back => Is(Buttons.Back);
        public ButtonState Start => Is(Buttons.Start);
        public ButtonState LeftShoulder => Is(Buttons.LeftShoulder);
        public ButtonState RightShoulder => Is(Buttons.RightShoulder);
        public ButtonState LeftStick => Is(Buttons.LeftStick);
        public ButtonState RightStick => Is(Buttons.RightStick);
        public ButtonState BigButton => Is(Buttons.BigButton);
    }
    public struct GamePadDPad
    {
        public GamePadDPad(ButtonState up, ButtonState down, ButtonState left, ButtonState right) { Up = up; Down = down; Left = left; Right = right; }
        public ButtonState Up { get; }
        public ButtonState Down { get; }
        public ButtonState Left { get; }
        public ButtonState Right { get; }
    }
    public struct GamePadThumbSticks
    {
        public GamePadThumbSticks(Vector2 left, Vector2 right) { Left = left; Right = right; }
        public Vector2 Left { get; }
        public Vector2 Right { get; }
    }
    public struct GamePadTriggers
    {
        public GamePadTriggers(float left, float right) { Left = left; Right = right; }
        public float Left { get; }
        public float Right { get; }
    }
    public struct GamePadState
    {
        readonly Buttons b;
        internal GamePadState(Buttons buttons, Vector2 left, Vector2 right, float lt, float rt, int packet)
        {
            b = buttons; IsConnected = true; PacketNumber = packet;
            ThumbSticks = new GamePadThumbSticks(left, right); Triggers = new GamePadTriggers(lt, rt);
        }
        public bool IsConnected { get; }
        public int PacketNumber { get; }
        public GamePadButtons Buttons => new GamePadButtons(b);
        public GamePadDPad DPad => new GamePadDPad(Is(Input.Buttons.DPadUp), Is(Input.Buttons.DPadDown), Is(Input.Buttons.DPadLeft), Is(Input.Buttons.DPadRight));
        public GamePadThumbSticks ThumbSticks { get; }
        public GamePadTriggers Triggers { get; }
        ButtonState Is(Buttons k) => (b & k) != 0 ? ButtonState.Pressed : ButtonState.Released;
        public bool IsButtonDown(Buttons k) => (All & k) == k;
        public bool IsButtonUp(Buttons k) => !IsButtonDown(k);
        Buttons All
        {
            get
            {
                var a = b; const float half = 0.24f, trigger = 0.12f; Vector2 l = ThumbSticks.Left, r = ThumbSticks.Right;
                if (l.X < -half) a |= Input.Buttons.LeftThumbstickLeft; if (l.X > half) a |= Input.Buttons.LeftThumbstickRight;
                if (l.Y < -half) a |= Input.Buttons.LeftThumbstickDown; if (l.Y > half) a |= Input.Buttons.LeftThumbstickUp;
                if (r.X < -half) a |= Input.Buttons.RightThumbstickLeft; if (r.X > half) a |= Input.Buttons.RightThumbstickRight;
                if (r.Y < -half) a |= Input.Buttons.RightThumbstickDown; if (r.Y > half) a |= Input.Buttons.RightThumbstickUp;
                if (Triggers.Left > trigger) a |= Input.Buttons.LeftTrigger; if (Triggers.Right > trigger) a |= Input.Buttons.RightTrigger;
                return a;
            }
        }
    }
    public static class GamePad
    {
        static int packet, lastButtons;
        public static GamePadState GetState(PlayerIndex player) => GetState(player, GamePadDeadZone.IndependentAxes);
        public static unsafe GamePadState GetState(PlayerIndex player, GamePadDeadZone deadZone)
        {
            if (player != PlayerIndex.One) return default;
            int* s = stackalloc int[7];
            if (Host.Pad(s) == 0) return default;
            if (s[0] != lastButtons) { lastButtons = s[0]; packet++; }
            float l = deadZone == GamePadDeadZone.None ? 0 : 7849, r = deadZone == GamePadDeadZone.None ? 0 : 8689;
            return new GamePadState((Buttons)s[0], new Vector2(Axis(s[3], l), Axis(s[4], l)), new Vector2(Axis(s[5], r), Axis(s[6], r)), s[1] / 255f, s[2] / 255f, packet);
        }
        static float Axis(int v, float dead) => v < -dead ? Math.Max(-1, (v + dead) / (32767 - dead)) : v > dead ? Math.Min(1, (v - dead) / (32767 - dead)) : 0;
        public static bool SetVibration(PlayerIndex player, float left, float right) => player == PlayerIndex.One;
    }

    public enum Keys
    {
        None = 0, Back = 8, Tab = 9, Enter = 13, Escape = 27, Space = 32, PageUp = 33, PageDown = 34, End = 35, Home = 36, Left = 37, Up = 38, Right = 39, Down = 40,
        Delete = 46, D0 = 48, D1, D2, D3, D4, D5, D6, D7, D8, D9, A = 65, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
        F1 = 112, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, LeftShift = 160, RightShift, LeftControl, RightControl, LeftAlt, RightAlt,
    }
    public struct KeyboardState
    {
        public bool IsKeyDown(Keys key) => Host.Key((int)key) != 0;
        public bool IsKeyUp(Keys key) => !IsKeyDown(key);
        public KeyState this[Keys key] => IsKeyDown(key) ? KeyState.Down : KeyState.Up;
        public Keys[] GetPressedKeys()
        {
            var l = new System.Collections.Generic.List<Keys>();
            foreach (Keys k in Enum.GetValues(typeof(Keys))) if (k != Keys.None && IsKeyDown(k)) l.Add(k);
            return l.ToArray();
        }
    }
    public static class Keyboard
    {
        public static KeyboardState GetState() => default;
        public static KeyboardState GetState(PlayerIndex player) => default;
    }
}
