import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "io.github.steam2quest"
    compileSdk = 34

    defaultConfig {
        applicationId = "io.github.bounciestsky152.steam2quest"
        // Horizon OS on Quest 2/3/3S/Pro is Android 12L (API 32) or newer.
        minSdk = 32
        // Quest store builds target API 32; newer targets also tighten
        // foreground-service rules this app does not need yet.
        targetSdk = 32
        versionCode = 1
        versionName = "0.1.0"
        // The commit a build came from (CI sets GITHUB_SHA). The app shows it
        // and logs it with each session, so a log can be matched to its build.
        buildConfigField("String", "COMMIT", "\"${(System.getenv("GITHUB_SHA") ?: "local").take(7)}\"")

        ndk {
            // The Quest is arm64. CI adds x86_64 (-Ps2q.abis=arm64-v8a,x86_64)
            // to run the app in an emulator.
            abiFilters += (project.findProperty("s2q.abis") as String? ?: "arm64-v8a").split(",")
        }
        externalNativeBuild {
            cmake {
                arguments += listOf("-DANDROID_STL=c++_shared")
            }
        }
    }

    signingConfigs {
        // A fixed debug key, so every debug APK (CI's included) installs over
        // the last one and keeps the app's data, the installed runtime among
        // it. It is public on purpose and only signs debug builds.
        getByName("debug") {
            storeFile = file("debug.keystore")
            storePassword = "android"
            keyAlias = "androiddebugkey"
            keyPassword = "android"
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildFeatures {
        prefab = true
        buildConfig = true
    }

    packaging {
        // PRoot must be a real file in nativeLibraryDir so it can be exec'd
        // (Android forbids exec from app data on API 29+ targets).
        jniLibs {
            useLegacyPackaging = true
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    lint {
        disable += "ExpiredTargetSdkVersion"
        abortOnError = false
    }
}

kotlin {
    compilerOptions {
        jvmTarget.set(JvmTarget.JVM_17)
    }
}

dependencies {
    implementation(project(":core"))
    implementation("org.khronos.openxr:openxr_loader_for_android:1.1.65")
}
