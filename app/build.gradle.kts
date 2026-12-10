import java.security.MessageDigest

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// The recompilers (kiln/src and kiln/include, without the installer reader, which doesn't affect game code)
fun recompilerId(): String {
    val root = rootProject.file("kiln")
    val md = MessageDigest.getInstance("SHA-1")
    listOf("src", "include").flatMap { d -> root.resolve(d).walkTopDown().filter { it.isFile }.toList() }
        .filter { !it.name.startsWith("inno") }
        .sortedBy { it.relativeTo(root).invariantSeparatorsPath }
        .forEach { f -> md.update(f.relativeTo(root).invariantSeparatorsPath.toByteArray()); md.update(f.readBytes()) }
    return md.digest().take(8).joinToString("") { "%02x".format(it) }
}

android {
    namespace = "com.hcode91.pocketkiln"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.hcode91.pocketkiln"
        minSdk = 29
        targetSdk = 35
        versionCode = 42
        versionName = "0.11.1-alpha"
        // Fingerprint of the recompilers' sources: a game built by an older recompiler can be rebuilt for the
        // improvements (optional; the runtime decides whether an old build still runs at all).
        buildConfigField("String", "RECOMP_ID", "\"${recompilerId()}\"")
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
    packaging { jniLibs { useLegacyPackaging = true } }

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
}
