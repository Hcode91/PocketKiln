plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.hcode91.pocketkiln"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.hcode91.pocketkiln"
        minSdk = 29
        targetSdk = 35
        versionCode = 21
        versionName = "0.4.11-alpha"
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

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    // Game configs (identification only, no game data) are bundled as assets.
    sourceSets["main"].assets.srcDir("$rootDir/games")

    // Personal builds only: a recompiled game library placed in app/personal-libs/<abi>/ is packaged
    // into the APK. This folder is git-ignored and never exists on CI, so public builds contain no game code.
    val personalLibs = file("personal-libs")
    if (personalLibs.exists()) sourceSets["main"].jniLibs.srcDir(personalLibs)

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
}

dependencies {
    implementation("androidx.documentfile:documentfile:1.0.1")
    implementation("androidx.core:core:1.13.1")
}
