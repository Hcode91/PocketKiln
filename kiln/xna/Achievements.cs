// Achievements for games that have none of their own (indie games couldn't): each is a rule about the running game, from
// the game's config, looked at a few times a second. SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Reflection;

namespace Microsoft.Xna.Framework
{
    /// <summary>
    /// A rule is whole numbers in the game's own objects compared with numbers, all of which have to hold:
    /// "player.highstage >= 5 &amp;&amp; player.bearf == 1", from the game's Game object. "all" is every other achievement.
    /// </summary>
    internal static class Achievements
    {
        private sealed class Test { public FieldInfo[] Path; public string Op; public long Value; }
        private sealed class Rule { public int Index; public bool All; public List<Test> Tests = new List<Test>(); }

        private const int Every = 10;       // updates between looks
        private static List<Rule> waiting;
        private static int tick;

        internal static void Check(object game)
        {
            if (waiting == null) Read(game.GetType());
            if (waiting.Count == 0 || ++tick < Every) return;
            tick = 0;
            for (int i = 0; i < waiting.Count;)
            {
                if (waiting[i].All || !Holds(waiting[i], game)) { i++; continue; }
                Host.Unlock(waiting[i].Index);
                waiting.RemoveAt(i);
            }
            if (waiting.Count == 1 && waiting[0].All) { Host.Unlock(waiting[0].Index); waiting.Clear(); }
        }

        private static bool Holds(Rule r, object game)
        {
            foreach (var t in r.Tests)
            {
                object at = game;
                foreach (var f in t.Path) { if (at == null) return false; at = f.GetValue(at); }
                if (at == null) return false;
                long v = Convert.ToInt64(at);
                bool ok = t.Op switch { "==" => v == t.Value, "!=" => v != t.Value, ">=" => v >= t.Value, "<=" => v <= t.Value, ">" => v > t.Value, _ => v < t.Value };
                if (!ok) return false;
            }
            return true;
        }

        private static void Read(Type game)
        {
            waiting = new List<Rule>();
            bool broken = false;
            for (int i = 0; ; i++)
            {
                string text = Host.AchievementRule(i);
                if (text == null) break;
                if (Host.Unlocked(i) != 0) continue;
                try { waiting.Add(Parse(game, i, text)); }
                catch (Exception e) { broken = true; Host.Log("achievement " + i + " (" + text + "): " + e.Message); }
            }
            // one that can't be earned mustn't let "all" be given without it
            if (broken) waiting.RemoveAll(r => r.All);
        }

        private static Rule Parse(Type game, int index, string text)
        {
            var rule = new Rule { Index = index };
            if (text.Trim() == "all") { rule.All = true; return rule; }
            foreach (var part in text.Split("&&"))
            {
                var w = part.Split(' ', StringSplitOptions.RemoveEmptyEntries);
                if (w.Length != 3 || Array.IndexOf(new[] { "==", "!=", ">=", "<=", ">", "<" }, w[1]) < 0) throw new FormatException("not a rule: " + part);
                var path = new List<FieldInfo>();
                var at = game;
                foreach (var name in w[0].Split('.'))
                {
                    FieldInfo f = null;
                    for (var t = at; t != null && f == null; t = t.BaseType)
                        f = t.GetField(name, BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.DeclaredOnly);
                    path.Add(f ?? throw new MissingFieldException(at.Name, name));
                    at = f.FieldType;
                }
                if (!at.IsPrimitive) throw new FormatException(w[0] + " isn't a number");
                rule.Tests.Add(new Test { Path = path.ToArray(), Op = w[1], Value = long.Parse(w[2]) });
            }
            return rule;
        }
    }
}
