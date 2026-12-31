package com.hcode91.pocketkiln

import java.io.File

/**
 * Achievements of the old Android games PocketKiln runs itself. The games still report them, to services that are gone
 * (GameStick's, Google Play's old one); they're kept on the phone instead, in the game's save folder: achievements.txt as
 * for every other game, and progress.txt ("<index> <percent>") for the ones that count up.
 */
object EngineAchievements {
    private fun game(id: String, title: String, steam: Int, vararg a: Achievement) =
        GameConfig(id = id, title = title, platform = "android", exe = "", sha1 = "", notes = "", steamApp = steam, achievements = a.toList())

    /** By package name. [Achievement.api] is the game's own id for it. */
    private val GAMES: Map<String, GameConfig> by lazy {
        fun b(tail: String, name: String, desc: String) = Achievement(name, desc, "CgkI_4C_rdYMEAIQ$tail")
        mapOf(
            "com.bedtime.backtobed" to game("backtobed-android", "Back to Bed", 308040,
                b("Aw", "Understanding the Basics", "Finish the first three levels"),
                b("Bw", "Deeper Into the Dream", "Finish the first dream world"),
                b("CA", "Back to Bed", "Finish the last level"),
                b("CQ", "Have We Been Here Before?", "Finish the first world in nightmare mode"),
                b("Cg", "So Much Easier the First Time", "Finish the whole game in nightmare mode"),
                b("Cw", "Grown Attached", "Spend ten minutes in one level"),
                b("DA", "Groundhog Night", "Let Bob walk over the edge ten times in one level"),
                b("DQ", "If at First You Don't Succeed", "Restart a level five times"),
                b("Dg", "The Button is Stuck!", "Fast-forward for five minutes in all"),
                b("Dw", "Just Five More Minutes", "Send ten walking clocks over the edge"),
                b("EA", "Patience is a Virtue", "Watch the credits to the end"),
                b("EQ", "No Time to Explain!", "Skip five cutscenes"),
                b("Eg", "Speedrunner", "Play levels 1 to 30 in under 45 minutes"),
                b("Ew", "Open Sesame", "Open a door in nightmare mode"),
                b("FA", "A Dog, a Whale and a Clock Walks Into a Hole...", "Send a dog, a whale and a clock into holes"),
                b("Bg", "Checkmate", "Scare five chess pieces"),
                b("FQ", "Elitist", "Play at 13:37"),
                b("Fg", "Now You are Thinking With...", "Go through thirty portals"),
                b("Fw", "Conserving Your Resources", "Finish level 8 moving only one apple"),
                b("GA", "Smart Guy, Huh?", "Find the shortcut in level 8 of the second world")),
            // GameStick's version; the numbers are GameStick's, the texts the game's own list
            "de.eiswuxe.blookid" to game("blookid-android", "Bloo Kid", 0,
                Achievement("50 Stars", "Gain 50 stars", "456"),
                Achievement("100 Stars", "Gain 100 stars", "457"),
                Achievement("200 Stars", "Gain 200 stars", "458"),
                Achievement("Bloo Kid", "Gain all 252 stars", "459"),
                Achievement("The End", "Beat the game", "460"),
                Achievement("Three in a Row", "Jump on three enemies without touching ground", "461"),
                Achievement("Four in a Row", "Jump on four enemies without touching ground", "462"),
                Achievement("Five in a Row", "Jump on five enemies without touching ground", "463"),
                Achievement("Six in a Row", "Jump on six enemies without touching ground", "464"),
                Achievement("World 1 Boss", "Beat the world 1 boss without getting hit", "465"),
                Achievement("World 2 Boss", "Beat the world 2 boss without getting hit", "466"),
                Achievement("World 3 Boss", "Beat the world 3 boss without getting hit", "467"),
                Achievement("World 4 Boss", "Beat the world 4 boss without getting hit", "468"),
                Achievement("World 5 Boss", "Beat the world 5 boss without getting hit", "469"),
                Achievement("World 6 Boss", "Beat the world 6 boss without getting hit", "470"),
                Achievement("World 7 Boss", "Beat the world 7 boss without getting hit", "471"),
                Achievement("Cloud Hopper", "Jump off a cloud 100 times", "472")),
            "com.ubisoft.princeofpersia.shadowandflame.ggp" to game("prince-shadow-flame-android", "Prince of Persia: The Shadow and the Flame", 0,
                Achievement("Blood on your hands", "Beat three palace guards", "02"),
                Achievement("The Great Escape", "Finish chapter 1", "01"),
                Achievement("Death from above", "Knock an enemy off a ledge", "17"),
                Achievement("Slice and Dice", "Knock an enemy into a slicer or spikes", "16"),
                Achievement("Lost Sword", "Find Rediah in the caves", "31"),
                Achievement("Kingslayer", "Beat the Skeleton King", "10"),
                Achievement("Up Up and Away", "Find a magic carpet", "04"),
                Achievement("Your Father's Sword", "Find Egeking in the ruined city", "11"),
                Achievement("Ride like the wind", "Find the flying horse", "05"),
                Achievement("Vivify", "Revive ten times", "14"),
                Achievement("Close Call", "Get past a crushing wall alive", "15"),
                Achievement("Abra Kadabra", "Solve the gate puzzle in chapter 11", "03"),
                Achievement("Weaponmaster", "Own every sword", "18"),
                Achievement("Black Belt", "Raise every combo to gold", "19"),
                Achievement("Wealthy", "Collect 5000 gold coins", "20"),
                Achievement("Is this it!", "Find the Blue Flame", "06"),
                Achievement("The Shadow", "Take the Shadow's form", "08"),
                Achievement("The Flame", "Take the Flame's form", "09"),
                Achievement("Avenger", "Beat Jaffar with the Blue Flame", "07"),
                Achievement("Stubborn", "Play a level again", "12"),
                Achievement("Treasure Hunter", "Find every chest", "13"),
                Achievement("Unstoppable", "Beat Jaffar within five minutes", "21"),
                Achievement("Invincible", "Collect every health upgrade", "22"),
                Achievement("Blood Lust", "Beat 100 enemies", "23"),
                Achievement("Explorer", "Explore every level completely", "27"),
                Achievement("340.29", "Finish the game in under 90 minutes", "24"),
                Achievement("299 792 458", "Finish the game in under 60 minutes", "25"),
                Achievement("Hardcore", "Beat Jaffar without using a potion", "30"),
                Achievement("Power Nap", "Finish chapter 13 in under 40 seconds", "32"),
                Achievement("Overachiever", "Get every other achievement", "28")),
        )
    }

    /** Games that show an unlock themselves. */
    private val OWN_POPUP = setOf("com.ubisoft.princeofpersia.shadowandflame.ggp")

    @JvmStatic fun forGame(pkg: String): GameConfig? = GAMES[pkg]

    /** The game's own ids of the ones unlocked so far. */
    @JvmStatic fun done(pkg: String, saves: File): Array<String> {
        val list = GAMES[pkg]?.achievements ?: return emptyArray()
        return Achievements.unlocked(saves).keys.mapNotNull { list.getOrNull(it)?.api }.toTypedArray()
    }

    /** The game reports progress ([percent], more of it or in all): the achievement's number if this unlocked it, else -1. */
    @JvmStatic fun report(pkg: String, saves: File, id: String, percent: Float, absolute: Boolean): Int {
        val i = GAMES[pkg]?.achievements?.indexOfFirst { it.api == id } ?: -1
        if (i < 0 || i in Achievements.unlocked(saves)) return -1
        val f = File(saves, "progress.txt")
        val all = HashMap<Int, Float>()
        runCatching { if (f.exists()) f.forEachLine { l -> l.split(" ").let { p -> all[p[0].toInt()] = p[1].toFloat() } } }
        val now = if (absolute) maxOf(percent, all[i] ?: 0f) else (all[i] ?: 0f) + percent
        if (now < 99.95f) {
            all[i] = now
            runCatching { f.writeText(all.entries.joinToString("") { "${it.key} ${it.value}\n" }) }
            return -1
        }
        File(saves, "achievements.txt").appendText("$i ${System.currentTimeMillis() / 1000}\n")
        return i
    }

    /** The list, over [a]'s screen; the pictures (from the game's Steam page) are there from the second time at the latest. */
    @JvmStatic fun show(a: android.app.Activity, pkg: String, saves: File, closed: Runnable?) {
        val g = GAMES[pkg] ?: return
        Achievements.showList(a, g, saves) { closed?.run() }
    }

    @JvmStatic fun popup(host: android.widget.FrameLayout, pkg: String): Achievements.Popup? = GAMES[pkg]?.takeIf { pkg !in OWN_POPUP }?.let {
        Achievements.fetchIcons(host.context, it) {}
        Achievements.Popup(host, it)
    }
}
