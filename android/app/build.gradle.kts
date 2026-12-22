plugins { id("com.android.application") }

android {
    namespace = "dev.ahport.atomicheart"
    compileSdk = 35
    ndkVersion = "27.3.13750724"
    buildToolsVersion = "35.0.0"
    defaultConfig {
        applicationId = "dev.ahport.atomicheart"
        minSdk = 29
        targetSdk = 35
        versionCode = 5
        versionName = "0.0.5"
        ndk { abiFilters += "arm64-v8a" }
        // Profiling from adb (simpleperf) only in development builds: AHPORT_PROFILEABLE=1.
        manifestPlaceholders["profileable"] = (System.getenv("AHPORT_PROFILEABLE") == "1").toString()
        val isLazy = System.getenv("AHPORT_LAZY_JIT") != "0"
        buildConfigField("boolean", "LAZY_JIT", isLazy.toString())
    }
    buildFeatures { buildConfig = true }
    packaging { jniLibs { useLegacyPackaging = true } }
    val ks = System.getenv("AHPORT_KEYSTORE")
    signingConfigs {
        if (ks != null) create("own") {
            storeFile = file(ks)
            storePassword = System.getenv("AHPORT_KEYSTORE_PASSWORD")
            keyAlias = System.getenv("AHPORT_KEY_ALIAS")
            keyPassword = System.getenv("AHPORT_KEY_PASSWORD")
        }
    }
    buildTypes {
        getByName("debug") { isDebuggable = true }
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName(if (ks != null) "own" else "debug")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

dependencies {
    // QR code for the Steam sign-in (Apache-2.0)
    implementation("com.google.zxing:core:3.5.3")
}
