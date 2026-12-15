plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// The recompilers' version: bump it by hand only when a change makes the code they write better (faster, fixed),
// so games built before it are offered an optional rebuild. Changes that don't alter the written code, or that
// are in the runtime (which every game picks up without a rebuild), leave it alone.
// 1: direct calls between a game's DLLs (Dec 2026)
// 2: iPhone: add/sub pc, pc, #n is a jump inside the function (Sonic Spinball's New Game) (Dec 2026)
val recompilerVersion = 2

android {
    namespace = "com.hcode91.pocketkiln"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.hcode91.pocketkiln"
        minSdk = 29
        targetSdk = 35
        versionCode = 50
        versionName = "0.17.0-alpha"
        // A game built by an older recompiler can be rebuilt for the improvements (optional; the runtime decides
        // whether an old build still runs at all).
        buildConfigField("int", "RECOMP_VERSION", "$recompilerVersion")
        ndk { abiFilters += listOf("arm64-v8a") }
        externalNativeBuild {
            cmake { arguments += listOf("-DANDROID_STL=c++_static") }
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
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.json:json:20240303")   // the real org.json (android.jar only has stubs)
}
