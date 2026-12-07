pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
    plugins {
        id("com.android.application") version "8.7.3"
        id("org.jetbrains.kotlin.android") version "2.0.21"
        id("org.jetbrains.kotlin.jvm") version "2.0.21"
    }
}

dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        mavenCentral()
    }
}

rootProject.name = "Steam2Quest"

// :core is plain Kotlin/JVM (bundle install, tar extraction, PRoot command
// line) and builds without the Android SDK: ./gradlew -Ps2q.coreOnly :core:test
include(":core")
if (!providers.gradleProperty("s2q.coreOnly").isPresent) {
    include(":app")
}
