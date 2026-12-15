package com.hcode91.pocketkiln.relic;

/** Host tests for JetpackJoyrideOfflineRule (./gradlew :app:testHost). */
public final class JetpackJoyrideOfflineRuleTest {
    static void check(boolean ok, String why) { if (!ok) throw new AssertionError(why); }

    static byte[] fake() {
        byte[] b = new byte[0xac5000];
        for (int[] p : JetpackJoyrideOfflineRule.PATCHES) JetpackJoyrideOfflineRule.put(b, p[0], p[1]);
        return b;
    }

    public static void main(String[] args) {
        // Another game, or another build of this one: nothing changes.
        check(JetpackJoyrideOfflineRule.apply(null).status == CompatibilityEvidence.Status.SKIPPED, "no library");
        JetpackJoyrideOfflineRule.Result other = JetpackJoyrideOfflineRule.apply(fake());
        check(other.status == CompatibilityEvidence.Status.SKIPPED && other.replacements.isEmpty(), "other build skipped: " + other.line());

        // The 1.8.8 code: every word replaced, nothing else touched.
        byte[] original = fake();
        JetpackJoyrideOfflineRule.Result r = JetpackJoyrideOfflineRule.patch(original, new JetpackJoyrideOfflineRule.Result());
        check(r.status == CompatibilityEvidence.Status.VERIFIED, r.line());
        byte[] fixed = r.replacements.get(JetpackJoyrideOfflineRule.LIBRARY);
        check(fixed != null && fixed.length == original.length, "same size");
        int diff = 0; for (int i = 0; i < original.length; i++) if (original[i] != fixed[i]) diff++;
        check(diff > 0 && diff <= 4 * JetpackJoyrideOfflineRule.PATCHES.length, "only patched words change (" + diff + ")");
        for (int[] p : JetpackJoyrideOfflineRule.PATCHES) check(JetpackJoyrideOfflineRule.word(fixed, p[0]) == p[2], "patched at " + Integer.toHexString(p[0]));
        check(JetpackJoyrideOfflineRule.word(original, 0x2036ec) == 0xe92d4008, "input not modified");

        // Unexpected code at any site: the library is left alone.
        byte[] wrong = fake(); JetpackJoyrideOfflineRule.put(wrong, 0x2036f0, 0);
        JetpackJoyrideOfflineRule.Result bad = JetpackJoyrideOfflineRule.patch(wrong, new JetpackJoyrideOfflineRule.Result());
        check(bad.status == CompatibilityEvidence.Status.UNSUPPORTED && bad.replacements.isEmpty(), bad.line());
        System.out.println("JetpackJoyrideOfflineRuleTest passed");
    }
}
