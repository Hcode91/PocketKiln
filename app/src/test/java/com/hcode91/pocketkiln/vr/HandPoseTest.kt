package com.hcode91.pocketkiln.vr

import org.junit.Assert.assertEquals
import org.junit.Test

class HandPoseTest {
    private fun hand(wrist: V3, knuckles: V3, index: V3, little: V3) = Hand(true).apply { joints[0].set(wrist); joints[5].set(knuckles + index); joints[9].set(knuckles - index); joints[17].set(knuckles + little); grip.set(Tracking.REST) }
    private val o = V3()
    @Test fun straightAhead() { val p = HandPose.of(hand(o, V3(0f, 0f, -.1f), V3(0f, .02f, 0f), V3(0f, -.05f, 0f))); assertEquals(0f, p[4], .01f); assertEquals(0f, p[6], .01f); assertEquals(-.45f, p[3], .001f) }
    @Test fun turnedLeft() { val p = HandPose.of(hand(o, V3(-.1f, 0f, 0f), V3(0f, .02f, 0f), V3(0f, -.05f, 0f))); assertEquals(1.571f, p[4], .01f); assertEquals(0f, p[6], .01f) }
    @Test fun up45() { val p = HandPose.of(hand(o, V3(0f, .07f, -.07f), V3(0f, 0f, 0f), V3(0f, -.03f, -.03f))); assertEquals(.785f, p[5], .01f); assertEquals(0f, p[6], .01f) }
    /** Palm down, right hand: the index finger is on the left, so the controller leans left (counter-clockwise). */
    @Test fun palmDown() { val p = HandPose.of(hand(o, V3(0f, 0f, -.1f), V3(-.02f, 0f, 0f), V3(.05f, 0f, 0f))); assertEquals(1.571f, p[6], .01f) }
    @Test fun palmDownTurned() { val p = HandPose.of(hand(o, V3(-.1f, 0f, 0f), V3(0f, 0f, .02f), V3(0f, 0f, -.05f))); assertEquals(1.571f, p[4], .2f); assertEquals(1.571f, p[6], .05f) }
}
