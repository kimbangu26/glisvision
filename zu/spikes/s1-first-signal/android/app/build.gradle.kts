plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "zu.spike.s1"
    compileSdk = 36

    defaultConfig {
        applicationId = "zu.spike.s1"
        minSdk = 29          // MediaFormat.KEY_MAX_B_FRAMES, WifiLock faible latence
        targetSdk = 35
        versionCode = 1
        versionName = "0.1-spike"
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
}
