plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "zu.camera"
    compileSdk = 36

    defaultConfig {
        applicationId = "zu.camera"
        minSdk = 29          // MediaFormat.KEY_MAX_B_FRAMES, WifiLock faible latence
        targetSdk = 35
        versionCode = 3
        versionName = "0.3.0"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    packaging {
        jniLibs { useLegacyPackaging = false }
    }
}

kotlin { compilerOptions { jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17) } }

dependencies {
    implementation(project(":tsmux"))
    implementation("io.github.thibaultbee.srtdroid:srtdroid-core:1.9.5")
    implementation("com.google.android.gms:play-services-code-scanner:16.1.0")   // lecture du QR de la régie (Google Play services)
}
