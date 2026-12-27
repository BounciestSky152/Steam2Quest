// CI only (copied into the Gradle user home's init.d): fetch Maven Central's
// artifacts from Google's mirror of it first. Maven Central rate-limits
// GitHub's runners at times (HTTP 429), and Gradle doesn't try the next
// repository after a 429. Anything the mirror lacks still comes from the
// repositories in settings.gradle.kts.
val mirror = "https://maven-central.storage-download.googleapis.com/maven2/"
beforeSettings {
    pluginManagement.repositories.maven(mirror) { name = "MavenCentralMirror" }
    dependencyResolutionManagement.repositories.maven(mirror) { name = "MavenCentralMirror" }
}
