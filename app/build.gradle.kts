plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// The recompilers' versions: bump one by hand only when a change makes the code that recompiler writes better (faster,
// fixed), so games built before it are offered an optional rebuild. Changes that don't alter the written code, or that
// are in a runtime (which every game picks up without a rebuild), leave them alone. Each recompiler has its own, so
// a change to one only offers a rebuild to the games it builds.
// The PC (x86 / x64) recompiler:
// 1: direct calls between a game's DLLs (Dec 2026)
// 2: shadow-stack (CET) instructions as on a PC without shadow stacks, for Unity 6's setjmp (Dec 2026)
val recompilerVersion = 12
// The ARM recompiler (iPhone and PS Vita games):
// 2: ARMv7 / Thumb-2 and NEON support (Dec 2026)
// 3: "add pc, pc, #n" (a computed jump, Sonic Spinball's New Game) (Dec 2026)
val armRecompilerVersion = 7

android {
    namespace = "com.hcode91.pocketkiln"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.hcode91.pocketkiln"
        minSdk = 29
        targetSdk = 35
        versionCode = 65
        versionName = "0.22.0-alpha"
        // A game built by an older recompiler can be rebuilt for the improvements (optional; the runtime decides
        // whether an old build still runs at all).
        buildConfigField("int", "RECOMP_VERSION", "$recompilerVersion")
        // the commit a build was made from (GitHub Actions sets GITHUB_SHA), shown in the log report: dev builds all
        // share one version number
        buildConfigField("String", "COMMIT", "\"${(System.getenv("GITHUB_SHA") ?: "local").take(7)}\"")
        buildConfigField("int", "ARM_RECOMP_VERSION", "$armRecompilerVersion")
        ndk { abiFilters += listOf("arm64-v8a") }
        externalNativeBuild {
            cmake { arguments += listOf("-DANDROID_STL=c++_static", "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON") }   // (16 KB-page phones)
        }
    }

    signingConfigs {
        // Fixed, public test key: local and fork builds, so each one installs as an update of the last.
        getByName("debug") {
            storeFile = file("debug.keystore")
            storePassword = "android"
            keyAlias = "androiddebugkey"
            keyPassword = "android"
        }
        // The private release key, when CI has it (see docs/signing.md): set from the repository secrets.
        val releaseStore = System.getenv("POCKETKILN_KEYSTORE")
        if (!releaseStore.isNullOrEmpty() && file(releaseStore).exists()) {
            create("release") {
                storeFile = file(releaseStore)
                storeType = "PKCS12"
                storePassword = System.getenv("POCKETKILN_KEYSTORE_PASSWORD")
                keyAlias = "pocketkiln"
                keyPassword = System.getenv("POCKETKILN_KEYSTORE_PASSWORD")
            }
        }
    }

    buildTypes {
        getByName("debug") { signingConfig = signingConfigs.getByName("debug") }
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.findByName("release") ?: signingConfigs.getByName("debug")
            externalNativeBuild { cmake { arguments += listOf("-DCMAKE_BUILD_TYPE=Release") } }
        }
    }

    buildFeatures { buildConfig = true }

    // This rule comes with CameraX's LiveData library and crashes this Android plugin's lint; PocketKiln has no LiveData of its own.
    lint { disable += "NullSafeMutableLiveData" }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    // Game configs (identification only, no game data) are bundled as assets.
    sourceSets["main"].assets.srcDir("$rootDir/games")

    // Licences: NOTICES.md, PocketKiln's own licence, the third-party licence texts in licenses/ and the exact
    // Termux package versions (written by termux_toolchain.py) go into assets/licenses/, shown from About.
    sourceSets["main"].assets.srcDir(layout.buildDirectory.dir("generated/notices"))

    // Personal builds only: a recompiled game library placed in app/personal-libs/<abi>/ is packaged
    // into the APK. This folder is git-ignored and never exists on CI, so public builds contain no game code.
    val personalLibs = file("personal-libs")
    if (personalLibs.exists()) sourceSets["main"].jniLibs.srcDir(personalLibs)

    // clang and lld for building games on the phone, put in app/toolchain-libs/<abi>/ by
    // tools/android/termux_toolchain.py (CI runs it before every build). They run as programs from
    // the app's library folder, so the libraries must be extracted on install.
    val toolchainLibs = file("toolchain-libs")
    if (toolchainLibs.exists()) sourceSets["main"].jniLibs.srcDir(toolchainLibs)
    // mkxp-z, the RPG Maker XP/VX/VX Ace player (GPL), prebuilt for arm64: third_party/rgss-player/README.md
    // Staged into app/rgss-libs/ by tools/android/stage_rgss_libs.sh with its libc++_shared.so renamed to
    // librgss_cxx_shared.so so it doesn't collide with Godot's NDK 29 libc++_shared.so.
    val rgssLibs = file("rgss-libs")
    if (rgssLibs.exists()) sourceSets["main"].jniLibs.srcDir(rgssLibs)
    // Godot's Android engine built from source with path overrides allowed (tools/android/build_godot.sh, run by CI):
    // it takes the place of the Maven package's copy, which only runs games packed inside the APK.
    val godotLibs = file("godot-libs")
    if (godotLibs.exists()) sourceSets["main"].jniLibs.srcDir(godotLibs)
    // XNA indie games: Microsoft's .NET runtime (Mono) and PocketKiln's own XNA, put there by tools/android/build_xna.sh
    val dotnetLibs = file("dotnet-libs")
    if (dotnetLibs.exists()) sourceSets["main"].jniLibs.srcDir(dotnetLibs)
    val dotnetAssets = file("dotnet-assets")
    if (dotnetAssets.exists()) sourceSets["main"].assets.srcDir(dotnetAssets)
    packaging {
        jniLibs {
            useLegacyPackaging = true
            pickFirsts += "lib/arm64-v8a/libgodot_android.so"   // the app's own (above) comes before the library's
        }
        // Steam's libraries (JavaSteam and what it uses) bring Java-only metadata several of them share; not used on Android
        resources {
            excludes += setOf("META-INF/versions/9/OSGI-INF/MANIFEST.MF", "META-INF/INDEX.LIST", "META-INF/DEPENDENCIES")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
}

val copyNotices by tasks.registering(Sync::class) {
    from("$rootDir/NOTICES.md") { into("licenses") }
    from("$rootDir/LICENSE") { into("licenses"); rename { "PocketKiln-MIT.txt" } }
    from("$rootDir/licenses") { into("licenses") }
    from(file("toolchain-notices")) { into("licenses") }
    into(layout.buildDirectory.dir("generated/notices"))
}
tasks.named("preBuild") { dependsOn(copyNotices) }

dependencies {
    implementation("androidx.documentfile:documentfile:1.0.1")
    implementation("androidx.core:core:1.13.1")
    // mods come as .zip or .7z archives (.7z needs xz for its LZMA streams: XZ for Java, declared once below)
    implementation("org.apache.commons:commons-compress:1.27.1")
    // Godot games run on Godot's own Android engine (MIT), at the version they were made with
    implementation("org.godotengine:godot:4.7.2.stable")
    implementation("androidx.fragment:fragment:1.8.6")   // GodotActivity is a FragmentActivity
    // Steam: signing in, and downloading a game's files (JavaSteam, MIT); ZXing draws the sign-in QR code (Apache 2.0)
    implementation("in.dragonbra:javasteam:1.8.0")
    implementation("in.dragonbra:javasteam-depotdownloader:1.8.0")
    // JavaSteam's own protobuf (it ships at run time): needed to build the Steam stats message
    compileOnly("com.google.protobuf:protobuf-java:4.31.1")
    // JavaSteam's cryptography on Android (it looks for SpongyCastle first), as GameNative has it (Bouncy Castle licence, MIT-style)
    implementation("com.madgag.spongycastle:prov:1.58.0.0")
    // Steam sends many games' files packed with zstd or LZMA; JavaSteam leaves those to these two (zstd-jni's Android
    // build carries its native library; BSD-2-Clause and 0BSD)
    implementation("com.github.luben:zstd-jni:1.5.7-6@aar")
    implementation("org.tukaani:xz:1.12")
    implementation("com.google.zxing:core:3.5.3")
    // OUYA / 32-bit Android games (brought over from PocketRelic): converting a game's APK and signing the converted copy
    // (apksig, Apache-2.0), reading and rewriting its code (smali's dexlib2, BSD-3-Clause, which needs Guava, Apache-2.0),
    // and the optional virtual controller and log capture through Shizuku (Apache-2.0)
    implementation("com.android.tools.build:apksig:8.7.3")
    implementation("org.smali:dexlib2:2.5.2")
    // J2ME games: their .jar's Java classes converted to Android code on the phone (dx, Apache-2.0)
    implementation("com.jakewharton.android.repackaged:dalvik-dx:16.0.1")
    implementation("com.google.guava:guava:33.3.1-android")
    implementation("dev.rikka.shizuku:api:13.1.5")
    implementation("dev.rikka.shizuku:provider:13.1.5")
    // Camera VR (Quest games): finding hands in the camera's pictures (MediaPipe and CameraX, Apache-2.0). MediaPipe's small
    // protobuf is left out: JavaSteam brings the full one, which has the same classes.
    implementation("com.google.mediapipe:tasks-vision:1.5.0") { exclude(group = "com.google.protobuf") }
    implementation("androidx.camera:camera-camera2:1.4.2")
    implementation("androidx.camera:camera-lifecycle:1.4.2")
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.json:json:20240303")   // the real org.json (android.jar only has stubs)
}

// ---------------------------------------------------------------- OUYA / 32-bit Android games (from PocketRelic)
// PocketRelic's game support lives in relic/ (GPL-3.0) and app/src/main/java/com/hcode91/pocketkiln/relic. Besides the
// Java code it needs a few native pieces, all built here from source:
//  - the GameMaker engine (relic/engine: a 32-bit ARM translator on dynarmic), a CMake project of its own because
//    dynarmic brings its own Zydis, which would clash with Kiln's in one CMake build;
//  - small 32-bit helper libraries the converter adds to a game when asked (low addresses, cheat menu, GL limit shim);
//  - the bridge code put into converted games (touch controls, saves, logs), as a DEX resource.
val relicDir = rootProject.file("relic")
fun ndkClang(): File {
    val ndk = android.ndkDirectory
    val host = listOf("linux-x86_64", "darwin-x86_64", "windows-x86_64").firstOrNull { File(ndk, "toolchains/llvm/prebuilt/$it/bin").isDirectory }
        ?: throw GradleException("NDK clang not found under $ndk")
    return File(ndk, "toolchains/llvm/prebuilt/$host/bin/clang" + if (host.startsWith("windows")) ".exe" else "")
}

// The bridge: compiled against android.jar and turned into one DEX file, packaged as res/raw/game_bridge.dex.
val relicBridgeClasses = layout.buildDirectory.dir("relic/game-bridge/classes")
val relicBridgeDex = layout.buildDirectory.dir("relic/game-bridge/dex")
val relicRes = layout.buildDirectory.dir("generated/relic/res")
val compileRelicBridge by tasks.registering(JavaCompile::class) {
    source(fileTree("$relicDir/game-bridge/src") { include("**/*.java") })
    classpath = files(android.bootClasspath)
    destinationDirectory.set(relicBridgeClasses)
    sourceCompatibility = "1.8"
    targetCompatibility = "1.8"
    options.compilerArgs.add("-Xlint:-options")
}
val dexRelicBridge by tasks.registering(JavaExec::class) {
    dependsOn(compileRelicBridge)
    // the newest build-tools' D8: the one AGP picks by default (34) fails on some of these classes
    classpath = files(provider {
        File(android.sdkDirectory, "build-tools").listFiles().orEmpty().filter { File(it, "lib/d8.jar").isFile }
            .maxByOrNull { dir -> dir.name.split('.', '-').map { it.toIntOrNull() ?: 0 }.fold(0L) { a, n -> a * 1000 + n } }
            ?.let { File(it, "lib/d8.jar") } ?: File(android.sdkDirectory, "build-tools/${android.buildToolsVersion}/lib/d8.jar")
    })
    mainClass.set("com.android.tools.r8.D8")
    inputs.dir(relicBridgeClasses)
    outputs.file(relicRes.map { it.file("raw/game_bridge.dex") })
    doFirst {
        val out = relicBridgeDex.get().asFile
        out.mkdirs()
        args = listOf("--release", "--min-api", "23", "--lib", android.bootClasspath[0].path, "--output", out.path) +
            fileTree(relicBridgeClasses.get().asFile).matching { include("**/*.class") }.files.map { it.path }
    }
    doLast {
        copy { from(File(relicBridgeDex.get().asFile, "classes.dex")); into(relicRes.get().dir("raw").asFile); rename { "game_bridge.dex" } }
    }
}

// The helper libraries, straight from the NDK's clang into res/raw.
fun relicHelper(name: String, src: String, target: String, extra: List<String>) = tasks.register<Exec>(name) {
    val source = File(relicDir, src)
    inputs.files(source.parentFile)
    val out = relicRes.map { it.file("raw/" + extra.first()) }
    outputs.file(out)
    doFirst {
        val file = out.get().asFile
        file.parentFile.mkdirs()
        commandLine(listOf(ndkClang().path, "--target=$target", "-shared", "-fPIC", "-O2", "-Wall", "-Werror", "-fvisibility=hidden",
            "-Wl,--build-id=sha1", "-Wl,-z,noexecstack", "-s", "-I", source.parentFile.path, "-o", file.path, source.path) + extra.drop(1))
    }
}
val relicHelpers = listOf(
    relicHelper("buildRelicLowAddress", "lowaddr/pocketouya_lowaddr.c", "armv7a-linux-androideabi21", listOf("pocketouya_lowaddr.so", "-llog")),
    relicHelper("buildRelicCheatMem32", "cheatmem/pocketouya_cheatmem.c", "armv7a-linux-androideabi21",
        listOf("pocketouya_cheatmem_v7a.so", "-Wl,-soname,libpocketouya_cheatmem.so", "-Wl,-z,max-page-size=16384")),
    relicHelper("buildRelicCheatMem64", "cheatmem/pocketouya_cheatmem.c", "aarch64-linux-android21",
        listOf("pocketouya_cheatmem_arm64.so", "-Wl,-soname,libpocketouya_cheatmem.so", "-Wl,-z,max-page-size=16384")),
    relicHelper("buildRelicGles", "glcaps/pocketouya_gles.c", "armv7a-linux-androideabi21",
        listOf("pocketouya_gles.so", "-Wl,-soname,libpogles.so", "-Wl,--no-as-needed", "-lGLESv2", "-ldl")),
)
android.sourceSets["main"].res.srcDir(relicRes)

// Quest games (vr/): what a converted one gets. The stand-in headset, which takes the place of its OpenXR loader, and the
// controls shown over it, as one library and one DEX file in res/raw. PocketKiln itself doesn't load either.
val vrDir = rootProject.file("vr")
fun vrLibrary(name: String, res: String, soname: String, dir: String, sources: List<String>, libs: List<String>) = tasks.register<Exec>(name) {
    inputs.dir("$vrDir/$dir")
    val out = relicRes.map { it.file("raw/$res.so") }
    outputs.file(out)
    doFirst {
        val file = out.get().asFile
        file.parentFile.mkdirs()
        val clang = ndkClang()
        commandLine(listOf(File(clang.parentFile, clang.name.replace("clang", "clang++")).path, "--target=aarch64-linux-android29", "-shared", "-fPIC", "-O2", "-Wall", "-Werror",
            "-std=c++17", "-static-libstdc++", "-fvisibility=hidden", "-s", "-Wl,-soname,$soname", "-Wl,-z,max-page-size=16384", "-Wl,-z,noexecstack", "-Wl,--build-id=sha1",
            "-I", "$vrDir/$dir", "-o", file.path) + sources.map { "$vrDir/$dir/$it" } + libs)
    }
}
val buildVrHeadset = vrLibrary("buildVrHeadset", "vr_headset", "libopenxr_loader.so", "runtime", listOf("runtime.cpp", "controls.cpp", "hand.cpp", "bare.cpp"), listOf("-lEGL", "-lGLESv3", "-llog", "-landroid"))
// the one that tells a game Meta isn't available
val buildVrMeta = vrLibrary("buildVrMeta", "vr_meta", "libovrplatformloader.so", "meta", listOf("platform.cpp"), listOf("-llog"))
val vrOverlayClasses = layout.buildDirectory.dir("vr/classes")
val compileVrOverlay by tasks.registering(JavaCompile::class) {
    source(fileTree("$vrDir/overlay/src") { include("**/*.java") })
    classpath = files(android.bootClasspath)
    destinationDirectory.set(vrOverlayClasses)
    sourceCompatibility = "1.8"
    targetCompatibility = "1.8"
    options.compilerArgs.add("-Xlint:-options")
}
val dexVrOverlay by tasks.registering(JavaExec::class) {
    dependsOn(compileVrOverlay)
    classpath = dexRelicBridge.get().classpath
    mainClass.set("com.android.tools.r8.D8")
    inputs.dir(vrOverlayClasses)
    outputs.file(relicRes.map { it.file("raw/vr_overlay.dex") })
    val dir = layout.buildDirectory.dir("vr/dex")
    doFirst {
        dir.get().asFile.mkdirs()
        args = listOf("--release", "--min-api", "26", "--lib", android.bootClasspath[0].path, "--output", dir.get().asFile.path) +
            fileTree(vrOverlayClasses.get().asFile).matching { include("**/*.class") }.files.map { it.path }
    }
    doLast { copy { from(File(dir.get().asFile, "classes.dex")); into(relicRes.get().dir("raw").asFile); rename { "vr_overlay.dex" } } }
}

// The engine: its own CMake build (with the SDK's CMake and Ninja and the app's NDK) into a jniLibs folder.
val relicEngineBuild = layout.buildDirectory.dir("relic/engine")
val relicEngineLibs = layout.buildDirectory.dir("generated/relic/jniLibs")
val buildRelicEngine by tasks.registering {
    inputs.dir("$relicDir/engine")
    outputs.file(relicEngineLibs.map { it.file("arm64-v8a/libpocketouya_engine.so") })
    doLast {
        val cmakeBin = File(android.sdkDirectory, "cmake/3.22.1/bin")
        val dir = relicEngineBuild.get().asFile
        dir.mkdirs()
        project.exec {
            commandLine(File(cmakeBin, "cmake").path, "-S", "$relicDir/engine", "-B", dir.path, "-G", "Ninja",
                "-DCMAKE_MAKE_PROGRAM=" + File(cmakeBin, "ninja").path,
                "-DCMAKE_TOOLCHAIN_FILE=" + File(android.ndkDirectory, "build/cmake/android.toolchain.cmake").path,
                "-DANDROID_ABI=arm64-v8a", "-DANDROID_PLATFORM=android-29", "-DANDROID_STL=c++_static", "-DCMAKE_BUILD_TYPE=Release",
                "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON")
        }
        project.exec { commandLine(File(cmakeBin, "cmake").path, "--build", dir.path, "--target", "pocketouya_engine") }
        copy { from(File(dir, "libpocketouya_engine.so")); into(relicEngineLibs.get().dir("arm64-v8a").asFile) }
    }
}
android.sourceSets["main"].jniLibs.srcDir(relicEngineLibs)
tasks.named("preBuild") { dependsOn(dexRelicBridge, buildRelicEngine, dexVrOverlay, buildVrHeadset, buildVrMeta); relicHelpers.forEach { dependsOn(it) } }

// PocketRelic's host tests for the conversion rules (pure JVM, with test-only stand-ins for the Android, Unity and
// game classes in relic/tests/bridge-stubs): gradlew :app:testRelicHost
val relicHostTestDeps by configurations.creating
dependencies {
    relicHostTestDeps("org.smali:dexlib2:2.5.2")
    relicHostTestDeps("com.google.guava:guava:33.3.1-android")
    relicHostTestDeps("org.json:json:20240303")
}
val relicHostTestClasses = layout.buildDirectory.dir("relic/host-tests/classes")
val relicJava = "src/main/java/com/hcode91/pocketkiln/relic"
val compileRelicHostTests by tasks.registering(JavaCompile::class) {
    source(files(listOf(
        "GameCompatibilityPatcher.java",
        "GameMakerPadPatcher.java",
        "ModernApkDoctor.java",
        "ApkRepairAssessment.java",
        "BinaryXml.java",
        "QuestConverter.java",
        "CompatibilityEvidence.java",
        "WritableRelocationRule.java",
        "OuyaServiceCleanupRule.java",
        "AirLoaderDiagnosticsRule.java",
        "NdkDependencyPathRule.java",
        "LegacySdkCrashRules.java",
        "DeviceIdRule.java",
        "CallGuardRules.java",
        "StubLibraryWriter.java",
        "PrivateLibraryStubs.java",
        "UnityEmbeddedRuntimePromotion.java",
        "OuyaStoreOfflineRule.java",
        "OuyaGameDataLocalRule.java",
        "GlUniformCountRule.java",
        "TvLayoutRule.java",
        "TvLandscapeRule.java",
        "TvScreenSizeRule.java",
        "WideScreenRule.java",
        "InputConfigRule.java",
        "ObbImport.java",
        "LowAddressRule.java",
        "LaunchHook.java",
        "SurfaceDetachRule.java",
        "ScaleformGlesRule.java",
        "JetpackJoyrideOfflineRule.java",
        "UhidGamepad.java",
        "StoreClient.java",
        "OuyaControllerPlayersRule.java",
        "OuyaAccountRule.java",
        "AndEngineBase64Rule.java",
        "ClickteamSurfaceLayoutRule.java",
        "JavascriptInterfaceRule.java",
        "WebViewThreadRule.java",
        "DetectedFinalizerRule.java",
        "SharedCompatibilityRepairs.java",
        "ExperimentalUnityRuntimeRepair.java",
        "UnityCpuStringRule.java",
        "ArmFinalizerDetector.java",
        "NativeStartupChecks.java",
        "ArmRuntimePicRepair.java",
        "NativeRuntimeRepair.java",
        "MarmaladeRuntimeRepair.java",
        "ArmLiteralPicRepair.java",
        "EngineInput.java",
        "ApkRebuilder.java",
        "ConversionRecord.java",
        "ManifestPatcher.java",
        "GameLogProviderRule.java",
        "TombstoneText.java"
    ).map { "$relicJava/$it" }))
    source(fileTree("$relicDir/game-bridge/src") {
        include("**/*.java")
        exclude("**/TouchControls.java", "**/CheatMenu.java", "**/AndroidPadSink.java", "**/AirPadSink.java",
            "**/VirtualDeviceSink.java", "**/GameLog.java", "**/SaveStore.java")
    })
    source(fileTree("$relicDir/tests/bridge-stubs") { include("**/*.java") })
    source(files(listOf(
        "PlatformCrashRulesTest.java",
        "LegacyServiceStartTest.java",
        "DeviceIdRuleTest.java",
        "OuyaGameDataLocalRuleTest.java",
        "GlUniformCountRuleTest.java",
        "OuyaAccountAndEngineRulesTest.java",
        "OuyaStoreOfflineRuleTest.java",
        "OuyaControllerPlayersRuleTest.java",
        "TvLayoutRuleTest.java",
        "TvLandscapeRuleTest.java",
        "TvScreenSizeRuleTest.java",
        "ObbImportTest.java",
        "LowAddressRuleTest.java",
        "SurfaceDetachRuleTest.java",
        "ScaleformGlesRuleTest.java",
        "JetpackJoyrideOfflineRuleTest.java",
        "UhidGamepadTest.java",
        "VirtualPadStateTest.java",
        "MemoryScannerTest.java",
        "StoreClientTest.java",
        "TombstoneTextTest.java",
        "ClickteamSurfaceLayoutRuleTest.java",
        "JavascriptInterfaceRuleTest.java",
        "WebViewThreadRuleTest.java",
        "CallGuardRulesTest.java",
        "GameMakerPadTest.java",
        "PrivateLibraryStubsTest.java",
        "UnityEmbeddedRuntimePromotionTest.java",
        "GeneralCompatibilityTest.java",
        "LegacyOuyaInputTest.java",
        "AirLoaderDiagnosticsTest.java",
        "SharedCompatibilityRulesTest.java",
        "ModernApkDoctorTest.java",
        "QuestConverterTest.java",
        "NativeRuntimeRepairTest.java",
        "MarmaladeRuntimeRepairTest.java",
        "ArmLiteralPicRepairTest.java",
        "EngineInputTest.java",
        "VirtualPadTest.java",
        "OuyaPadSinkTest.java",
        "MarmaladePadSinkTest.java",
        "HostTests.java"
    ).map { "$relicDir/tests/$it" }))
    classpath = relicHostTestDeps
    destinationDirectory.set(relicHostTestClasses)
    sourceCompatibility = "17"
    targetCompatibility = "17"
}
tasks.register<JavaExec>("testRelicHost") {
    dependsOn(compileRelicHostTests)
    classpath = files(relicHostTestClasses) + relicHostTestDeps
    mainClass.set("HostTests")
}
