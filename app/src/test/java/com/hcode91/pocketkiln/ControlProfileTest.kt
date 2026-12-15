package com.hcode91.pocketkiln

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class ControlProfileTest {
    private val full = ControlProfile(
        name = "Mine",
        layout = ControlProfile.LAYOUT_FADED,
        buttons = listOf(
            ControlProfile.TouchButton(1, 0.2f, 0.8f, 80, true, "Jump", Binding.Pad("A")),
            ControlProfile.TouchButton(2, 0.9f, 0.1f, 52, false, "Map", Binding.Key('M'.code)),
            ControlProfile.TouchButton(3, 0.5f, 0.5f, 64, true, "", Binding.Swipe(0.1f, 0.2f, 0.7f, 0.2f, 300)),
        ),
        gestures = mapOf("tap2" to Binding.Mouse(1), "pinch_out" to Binding.Pinch(0.5f, 0.5f, true), "tap3" to Binding.Tap(0.3f, 0.4f, 2)),
        physical = mapOf("key:96" to Binding.Key(0x20), "axis:rt" to Binding.Hold(0.6f, 0.6f), "axis:ls_up" to Binding.Wheel(1)),
    )

    @Test fun roundTrips() {
        assertEquals(full, ControlProfile.fromJson(JSONObject(full.toJson().toString())))
    }

    @Test fun exportsAndImports() {
        val (p, game) = ControlProfiles.import(ControlProfiles.export("pvz-replanted-steam", "PvZ", full))!!
        assertEquals(full, p)
        assertEquals("pvz-replanted-steam", game)
        assertNull(ControlProfiles.import("{\"profile\":{}}"))
        assertNull(ControlProfiles.import("not json"))
    }

    @Test fun badValuesAreKeptInRange() {
        val p = ControlProfile.fromJson(JSONObject("""{"name":"","layout":"weird","buttons":[{"x":7,"y":-1,"size":5000,
            "binding":{"type":"key","vk":999}}],"gestures":{"nope":{"type":"mouse"},"tap2":{"type":"none"}},
            "physical":{"key:4":{"type":"pad","button":"Z"}}}"""))
        assertEquals(ControlProfile.DEFAULT_NAME, p.name)
        assertEquals(ControlProfile.LAYOUT_SHOWN, p.layout)
        assertEquals(1f, p.buttons[0].x)
        assertEquals(0f, p.buttons[0].y)
        assertEquals(200, p.buttons[0].size)
        assertEquals(Binding.None, p.buttons[0].binding)
        assertEquals(emptyMap<String, Binding>(), p.gestures)
        assertEquals(emptyMap<String, Binding>(), p.physical)
    }

    @Test fun freeNames() {
        val l = listOf(ControlProfile("A"), ControlProfile("A 2"))
        assertEquals("A 3", ControlProfiles.freeName(l, "A"))
        assertEquals("B", ControlProfiles.freeName(l, " B "))
    }

    @Test fun keyboardKeys() {
        assertEquals('Q'.code, Keys.vkFor(android.view.KeyEvent.KEYCODE_Q))
        assertEquals(0x70, Keys.vkFor(android.view.KeyEvent.KEYCODE_F1))
        assertEquals(0, Keys.vkFor(android.view.KeyEvent.KEYCODE_BUTTON_A))
    }
}
