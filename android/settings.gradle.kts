pluginManagement {
    repositories {
        google()
        // Google-hosted Maven Central mirror first: repo.maven.apache.org
        // rate-limits (HTTP 429) GitHub Actions runner IPs, and Gradle does
        // not reliably fall through to the next repository on a 429.
        maven { url = uri("https://maven-central.storage-download.googleapis.com/maven2") }
        mavenCentral()
        gradlePluginPortal()
    }
}
dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        maven { url = uri("https://maven-central.storage-download.googleapis.com/maven2") }
        mavenCentral()
    }
}
rootProject.name = "MOHEuropeanAssaultAndroid"
include(":app")
