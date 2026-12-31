/**
 * Runs every host test in turn (./gradlew :app:testHost): compatibility rules, patchers and input
 * code checked on a computer, with no phone. Add a new test's main() here.
 */
public final class HostTests {
    public static void main(String[] args) throws Exception {
        com.hcode91.pocketkiln.relic.GeneralCompatibilityTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.LegacyOuyaInputTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.AirLoaderDiagnosticsTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.PlatformCrashRulesTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.LegacyServiceStartTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.DeviceIdRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.OuyaGameDataLocalRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.GlUniformCountRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.OuyaAccountAndEngineRulesTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.OuyaStoreOfflineRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.OuyaControllerPlayersRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.TvLayoutRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.TvLandscapeRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.TvScreenSizeRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.LowAddressRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.SurfaceDetachRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.ScaleformGlesRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.JetpackJoyrideOfflineRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.UhidGamepadTest.main(new String[0]);
        VirtualPadStateTest.main(new String[0]);
        MemoryScannerTest.main(new String[0]);
        ObbImportTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.StoreClientTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.TombstoneTextTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.ClickteamSurfaceLayoutRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.JavascriptInterfaceRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.WebViewThreadRuleTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.CallGuardRulesTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.GameMakerPadTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.PrivateLibraryStubsTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.UnityEmbeddedRuntimePromotionTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.SharedCompatibilityRulesTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.NativeRuntimeRepairTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.MarmaladeRuntimeRepairTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.EngineInputTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.ArmLiteralPicRepairTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.ModernApkDoctorTest.main(new String[0]);
        com.hcode91.pocketkiln.relic.QuestConverterTest.main(new String[0]);
        VirtualPadTest.main(new String[0]);
        OuyaPadSinkTest.main(new String[0]);
        MarmaladePadSinkTest.main(new String[0]);
    }
}
