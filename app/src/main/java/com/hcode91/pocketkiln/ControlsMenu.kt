package com.hcode91.pocketkiln

import android.app.Activity
import android.app.AlertDialog
import android.app.Dialog
import android.text.InputType
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.widget.EditText
import android.widget.Toast

/**
 * The control profile menus: switching, making, renaming, copying, deleting, exporting and importing profiles, and in
 * the game, editing the active one (its on-screen buttons, controller and keyboard mapping, gestures, and how the
 * game's own layout shows).
 */
class ControlsMenu(private val a: Activity, private val gameId: String, private val gameTitle: String, private val host: Host) {
    interface Host {
        /** The profile in use changed (switched to, or edited): apply it. */
        fun applied(p: ControlProfile)
        /** Save [text] as a file named [name] the player picks where to put. */
        fun exportFile(name: String, text: String)
        /** Let the player pick a file, and give its text. */
        fun importFile(got: (String) -> Unit)
        /** In the game: enter on-screen button edit mode. Null outside the game. */
        val editButtons: (() -> Unit)? get() = null
        /** In the game: let the player choose a point of the screen (or a swipe), as fractions. Null outside the game. */
        val pickSpot: ((swipe: Boolean, done: (FloatArray?) -> Unit) -> Unit)? get() = null
        /** A menu closed (to hide the system bars again in the game). */
        fun closed() {}
    }

    private val inGame get() = host.pickSpot != null
    private fun state() = ControlProfiles.load(a, gameId)
    private fun active() = state().let { (l, n) -> l.first { it.name == n } }

    /** Replaces the active profile with [p] (same position in the list) and applies it. */
    private fun saveActive(p: ControlProfile) {
        val (l, n) = state()
        val list = l.map { if (it.name == n) p else it }
        ControlProfiles.save(a, gameId, list, p.name)
        host.applied(p)
    }

    private fun toast(s: String) = Toast.makeText(a, s, Toast.LENGTH_SHORT).show()

    private fun dialog(b: AlertDialog.Builder) = b.setOnDismissListener { host.closed() }.show()

    // ---- profiles ----

    fun show() {
        val (list, activeName) = state()
        val p = list.first { it.name == activeName }
        val items = mutableListOf<Pair<String, () -> Unit>>()
        items += "Profile: ${p.name}  (switch)" to { switchProfile() }
        if (inGame) {
            items += "On-screen buttons (${p.buttons.size})" to { host.editButtons?.invoke() }
            items += "Controller & keyboard mapping (${p.physical.size})" to { physicalMenu() }
            items += "Screen gestures (${p.gestures.size})" to { gestureMenu() }
            items += "Game's own touch layout: ${layoutName(p.layout)}" to { layoutMenu() }
        }
        items += "New profile" to { newProfile() }
        items += "Rename this profile" to { rename() }
        items += "Copy this profile" to { copy() }
        if (list.size > 1) items += "Delete this profile" to { delete() }
        items += "Export this profile" to { export() }
        items += "Import a profile" to { import() }
        dialog(AlertDialog.Builder(a)
            .setTitle("Controls")
            .apply { if (!inGame) setMessage("To change a profile's buttons and mapping, play the game and press Back → Controls.") }
            .setItems(items.map { it.first }.toTypedArray()) { _, k -> items[k].second() }
            .setNegativeButton("Close", null))
    }

    private fun layoutName(l: String) = when (l) {
        ControlProfile.LAYOUT_FADED -> "faded"
        ControlProfile.LAYOUT_HIDDEN -> "hidden"
        else -> "shown"
    }

    private fun switchProfile() {
        val (list, activeName) = state()
        val names = list.map { it.name }
        dialog(AlertDialog.Builder(a)
            .setTitle("Play with")
            .setSingleChoiceItems(names.toTypedArray(), names.indexOf(activeName)) { d, k ->
                ControlProfiles.setActive(a, gameId, names[k])
                host.applied(list[k])
                d.dismiss()
                toast("Playing with ${names[k]}")
            }
            .setNegativeButton("Cancel", null))
    }

    private fun askName(title: String, start: String, got: (String) -> Unit) {
        val e = EditText(a).apply { setText(start); setSelection(text.length); inputType = InputType.TYPE_CLASS_TEXT; isSingleLine = true }
        dialog(AlertDialog.Builder(a).setTitle(title).setView(e)
            .setPositiveButton("OK") { _, _ -> e.text.toString().trim().takeIf { it.isNotEmpty() }?.let(got) }
            .setNegativeButton("Cancel", null))
    }

    private fun newProfile() = askName("New profile", "My controls") { name ->
        val (l, _) = state()
        val p = ControlProfile(ControlProfiles.freeName(l, name))
        ControlProfiles.save(a, gameId, l + p, p.name)
        host.applied(p)
        toast("Playing with ${p.name}")
        if (inGame) show()
    }

    private fun rename() {
        val p = active()
        askName("Rename profile", p.name) { name ->
            val (l, n) = state()
            val others = l.filter { it.name != n }
            val renamed = p.copy(name = ControlProfiles.freeName(others, name))
            ControlProfiles.save(a, gameId, l.map { if (it.name == n) renamed else it }, renamed.name)
            host.applied(renamed)
        }
    }

    private fun copy() {
        val p = active()
        askName("Name of the copy", "${p.name} copy") { name ->
            val (l, _) = state()
            val c = p.copy(name = ControlProfiles.freeName(l, name))
            ControlProfiles.save(a, gameId, l + c, c.name)
            host.applied(c)
            toast("Playing with ${c.name}")
        }
    }

    private fun delete() {
        val p = active()
        dialog(AlertDialog.Builder(a).setTitle("Delete ${p.name}?")
            .setPositiveButton("Delete") { _, _ ->
                val (l, _) = state()
                val left = l.filter { it.name != p.name }.ifEmpty { listOf(ControlProfile(ControlProfile.DEFAULT_NAME)) }
                ControlProfiles.save(a, gameId, left, left[0].name)
                host.applied(left[0])
                toast("Playing with ${left[0].name}")
            }
            .setNegativeButton("Cancel", null))
    }

    private fun export() {
        val p = active()
        val safe = "$gameTitle ${p.name}".replace(Regex("[^A-Za-z0-9 ._-]"), "").trim().ifEmpty { "controls" }
        host.exportFile("$safe.kilncontrols.json", ControlProfiles.export(gameId, gameTitle, p))
    }

    private fun import() = host.importFile { text ->
        val got = ControlProfiles.import(text)
        if (got == null) { toast("That isn't a PocketKiln controls file"); return@importFile }
        val (p, forGame) = got
        fun add() {
            val (l, _) = state()
            val named = p.copy(name = ControlProfiles.freeName(l, p.name))
            ControlProfiles.save(a, gameId, l + named, named.name)
            host.applied(named)
            toast("Imported ${named.name}")
        }
        if (forGame.isNotEmpty() && forGame != gameId) dialog(AlertDialog.Builder(a)
            .setTitle("Made for another game")
            .setMessage("This profile was made for a different game ($forGame). Its buttons and spots may not fit this one. Import it anyway?")
            .setPositiveButton("Import") { _, _ -> add() }
            .setNegativeButton("Cancel", null))
        else add()
    }

    private fun layoutMenu() {
        val p = active()
        val values = listOf(ControlProfile.LAYOUT_SHOWN, ControlProfile.LAYOUT_FADED, ControlProfile.LAYOUT_HIDDEN)
        dialog(AlertDialog.Builder(a).setTitle("The game's own touch layout")
            .setSingleChoiceItems(arrayOf("Shown", "Faded", "Hidden (only your buttons and gestures)"), values.indexOf(p.layout)) { d, k ->
                saveActive(p.copy(layout = values[k])); d.dismiss(); show()
            }
            .setNegativeButton("Back") { _, _ -> show() })
    }

    // ---- on-screen buttons (called from the edit mode) ----

    fun addButton() {
        val p = active()
        val b = ControlProfile.TouchButton(id = System.currentTimeMillis(), x = 0.5f, y = 0.5f, label = "")
        pickBinding("What the new button does", Binding.None) { bind ->
            val made = b.copy(binding = bind, label = shortLabel(bind))
            saveActive(p.copy(buttons = active().buttons + made))
        }
    }

    fun buttonMenu(b: ControlProfile.TouchButton) {
        val items = listOf(
            "Does: ${b.binding.describe()}",
            "Label: ${b.label.ifEmpty { "(none)" }}",
            "Size: ${b.size} dp",
            "Shape: ${if (b.round) "round" else "square"}",
            "Delete this button",
        )
        dialog(AlertDialog.Builder(a).setTitle("Button")
            .setItems(items.toTypedArray()) { _, k ->
                when (k) {
                    0 -> pickBinding("What the button does", b.binding) { bind -> updateButton(b.copy(binding = bind)) }
                    1 -> askName("Label (up to 12 letters)", b.label) { updateButton(b.copy(label = it.take(12))) }
                    2 -> sizeMenu(b)
                    3 -> updateButton(b.copy(round = !b.round))
                    4 -> saveActive(active().let { p -> p.copy(buttons = p.buttons.filter { it.id != b.id }) })
                }
            }
            .setNegativeButton("Done", null))
    }

    private fun sizeMenu(b: ControlProfile.TouchButton) {
        val sizes = listOf(40, 52, 64, 80, 96, 120, 150)
        dialog(AlertDialog.Builder(a).setTitle("Size")
            .setSingleChoiceItems(sizes.map { "$it dp" }.toTypedArray(), sizes.indexOf(b.size)) { d, k ->
                updateButton(b.copy(size = sizes[k])); d.dismiss()
            })
    }

    fun updateButton(b: ControlProfile.TouchButton) {
        val p = active()
        saveActive(p.copy(buttons = p.buttons.map { if (it.id == b.id) b else it }))
    }

    private fun shortLabel(b: Binding): String = when (b) {
        is Binding.Pad -> b.button.take(5)
        is Binding.Key -> Keys.name(b.vk).take(5)
        is Binding.Mouse -> listOf("LMB", "RMB", "MMB").getOrElse(b.button) { "M" }
        is Binding.Wheel -> if (b.dir > 0) "W↑" else "W↓"
        is Binding.Tap -> if (b.fingers == 2) "Tap2" else "Tap"
        is Binding.Hold -> "Hold"
        is Binding.Swipe -> "Swipe"
        is Binding.Pinch -> if (b.out) "Zoom+" else "Zoom-"
        Binding.None -> ""
    }

    // ---- controller & keyboard ----

    private fun physicalMenu() {
        val p = active()
        val keys = p.physical.keys.toList()
        val items = keys.map { "${ControlProfile.inputName(it)}  →  ${p.physical.getValue(it).describe()}" } +
            listOf("+ Add: press a button or key", "+ Add: a trigger or stick direction")
        dialog(AlertDialog.Builder(a).setTitle("Controller & keyboard")
            .setMessage(if (keys.isEmpty()) "Nothing remapped: buttons and keys do what they do by default." else
                "Remapped inputs do this instead of what they do by default. Tap one to change or remove it.")
            .setItems(items.toTypedArray()) { _, k ->
                when {
                    k < keys.size -> physicalEntry(keys[k])
                    k == keys.size -> capture { input -> physicalEntry(input) }
                    else -> {
                        val ax = ControlProfile.AXIS_INPUTS.keys.toList()
                        dialog(AlertDialog.Builder(a).setTitle("Which one")
                            .setItems(ax.map { ControlProfile.AXIS_INPUTS.getValue(it) }.toTypedArray()) { _, j -> physicalEntry(ax[j]) }
                            .setNegativeButton("Back") { _, _ -> physicalMenu() })
                    }
                }
            }
            .setNegativeButton("Back") { _, _ -> show() })
    }

    private fun physicalEntry(input: String) {
        val p = active()
        val now = p.physical[input]
        if (now == null) {
            pickBinding("${ControlProfile.inputName(input)} does", Binding.None, { physicalMenu() }) { bind ->
                saveActive(active().let { it.copy(physical = it.physical + (input to bind)) }); physicalMenu()
            }
            return
        }
        dialog(AlertDialog.Builder(a).setTitle(ControlProfile.inputName(input))
            .setItems(arrayOf("Does: ${now.describe()} (change)", "Back to what it does by default")) { _, k ->
                if (k == 0) pickBinding("${ControlProfile.inputName(input)} does", now, { physicalMenu() }) { bind ->
                    saveActive(active().let { it.copy(physical = it.physical + (input to bind)) }); physicalMenu()
                } else { saveActive(active().let { it.copy(physical = it.physical - input) }); physicalMenu() }
            }
            .setNegativeButton("Back") { _, _ -> physicalMenu() })
    }

    /** Waits for a controller button, keyboard key, trigger or stick push, and gives its input name. */
    private fun capture(got: (String) -> Unit) {
        val d = object : Dialog(a) {
            override fun dispatchKeyEvent(e: KeyEvent): Boolean {
                val code = e.keyCode
                if (code == KeyEvent.KEYCODE_BACK || code == KeyEvent.KEYCODE_VOLUME_UP || code == KeyEvent.KEYCODE_VOLUME_DOWN ||
                    code == KeyEvent.KEYCODE_HOME) return super.dispatchKeyEvent(e)
                if (e.action == KeyEvent.ACTION_UP) { dismiss(); got("key:$code") }
                return true
            }
            override fun dispatchGenericMotionEvent(e: MotionEvent): Boolean {
                if (e.source and InputDevice.SOURCE_JOYSTICK != InputDevice.SOURCE_JOYSTICK) return super.dispatchGenericMotionEvent(e)
                val name = ControlProfileInput.axisPushed(e) ?: return true
                dismiss(); got(name)
                return true
            }
        }
        d.setTitle("Press a button or key")
        d.setContentView(android.widget.TextView(a).apply {
            text = "Press the controller button, keyboard key, trigger or stick direction to remap.\n\nBack to cancel."
            val pad = (20 * a.resources.displayMetrics.density).toInt()
            setPadding(pad, pad, pad, pad)
            textSize = 16f
        })
        d.setOnDismissListener { host.closed() }
        d.show()
    }

    // ---- gestures ----

    private fun gestureMenu() {
        val p = active()
        val keys = ControlProfile.GESTURES.keys.toList()
        val items = keys.map { "${ControlProfile.GESTURES.getValue(it)}  →  ${p.gestures[it]?.describe() ?: "nothing"}" }
        dialog(AlertDialog.Builder(a).setTitle("Screen gestures")
            .setMessage("Gestures work anywhere on the screen. The game's own layout still feels the fingers, so they work best with it faded or hidden.")
            .setItems(items.toTypedArray()) { _, k ->
                val g = keys[k]
                pickBinding(ControlProfile.GESTURES.getValue(g), p.gestures[g] ?: Binding.None, { gestureMenu() }) { bind ->
                    saveActive(active().let { if (bind == Binding.None) it.copy(gestures = it.gestures - g) else it.copy(gestures = it.gestures + (g to bind)) })
                    gestureMenu()
                }
            }
            .setNegativeButton("Back") { _, _ -> show() })
    }

    // ---- what an input does ----

    /** Lets the player choose an action: a controller button, key, mouse button or wheel, or a touch action at a spot. */
    fun pickBinding(title: String, now: Binding, back: (() -> Unit)? = null, got: (Binding) -> Unit) {
        val kinds = mutableListOf(
            "Controller button" to { pickPad(title, got) },
            "Keyboard key" to { pickKey(title, got) },
            "Mouse button" to {
                dialog(AlertDialog.Builder(a).setTitle(title).setItems(arrayOf("Left click", "Right click", "Middle click")) { _, k -> got(Binding.Mouse(k)) })
            },
            "Mouse wheel" to {
                dialog(AlertDialog.Builder(a).setTitle(title).setItems(arrayOf("Wheel up", "Wheel down")) { _, k -> got(Binding.Wheel(if (k == 0) 1 else -1)) })
            },
        )
        host.pickSpot?.let { spot ->
            kinds += "Tap at a spot" to { spot(false) { f -> if (f != null) got(Binding.Tap(f[0], f[1])) } }
            kinds += "Two-finger tap at a spot (right-click)" to { spot(false) { f -> if (f != null) got(Binding.Tap(f[0], f[1], 2)) } }
            kinds += "Hold at a spot" to { spot(false) { f -> if (f != null) got(Binding.Hold(f[0], f[1])) } }
            kinds += "Swipe" to { spot(true) { f -> if (f != null) got(Binding.Swipe(f[0], f[1], f[2], f[3])) } }
            kinds += "Pinch out (zoom in) at a spot" to { spot(false) { f -> if (f != null) got(Binding.Pinch(f[0], f[1], true)) } }
            kinds += "Pinch in (zoom out) at a spot" to { spot(false) { f -> if (f != null) got(Binding.Pinch(f[0], f[1], false)) } }
        }
        kinds += "Nothing" to { got(Binding.None) }
        dialog(AlertDialog.Builder(a).setTitle(title)
            .apply { if (now != Binding.None) setMessage("Now: ${now.describe()}") }
            .setItems(kinds.map { it.first }.toTypedArray()) { _, k -> kinds[k].second() }
            .setNegativeButton(if (back != null) "Back" else "Cancel") { _, _ -> back?.invoke() })
    }

    private fun pickPad(title: String, got: (Binding) -> Unit) {
        val names = Binding.PAD_BUTTONS.keys.toList()
        dialog(AlertDialog.Builder(a).setTitle(title)
            .setItems(names.map { Binding.PAD_BUTTONS.getValue(it) }.toTypedArray()) { _, k -> got(Binding.Pad(names[k])) })
    }

    private fun pickKey(title: String, got: (Binding) -> Unit) {
        val keys = Keys.ALL
        dialog(AlertDialog.Builder(a).setTitle(title)
            .setItems(keys.map { it.second }.toTypedArray()) { _, k -> got(Binding.Key(keys[k].first)) })
    }
}

/** Reading a controller's axes as the inputs a profile can remap: triggers pulled and sticks pushed past half way. */
object ControlProfileInput {
    private const val PAST = 0.5f

    /** The axis inputs held right now, by name (see [ControlProfile.AXIS_INPUTS]). */
    fun held(e: MotionEvent): Set<String> {
        fun ax(a: Int) = e.getAxisValue(a)
        val s = HashSet<String>()
        if (maxOf(ax(MotionEvent.AXIS_LTRIGGER), ax(MotionEvent.AXIS_BRAKE)) > PAST) s += "axis:lt"
        if (maxOf(ax(MotionEvent.AXIS_RTRIGGER), ax(MotionEvent.AXIS_GAS)) > PAST) s += "axis:rt"
        val lx = ax(MotionEvent.AXIS_X); val ly = ax(MotionEvent.AXIS_Y)
        val rx = ax(MotionEvent.AXIS_Z); val ry = ax(MotionEvent.AXIS_RZ)
        if (ly < -PAST) s += "axis:ls_up"; if (ly > PAST) s += "axis:ls_down"
        if (lx < -PAST) s += "axis:ls_left"; if (lx > PAST) s += "axis:ls_right"
        if (ry < -PAST) s += "axis:rs_up"; if (ry > PAST) s += "axis:rs_down"
        if (rx < -PAST) s += "axis:rs_left"; if (rx > PAST) s += "axis:rs_right"
        return s
    }

    /** The first axis input pushed in [e], for capturing one. */
    fun axisPushed(e: MotionEvent): String? = held(e).firstOrNull()
}
