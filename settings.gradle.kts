// Maven Central through Google's mirror first: Maven Central itself keeps answering CI's runners with
// "429 Too Many Requests"; it stays listed after the mirror in case the mirror lacks something.
pluginManagement {
    repositories { google(); maven("https://maven-central.storage-download.googleapis.com/maven2/"); mavenCentral(); gradlePluginPortal() }
}
dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories { google(); maven("https://maven-central.storage-download.googleapis.com/maven2/"); mavenCentral() }
}
rootProject.name = "PocketKiln"
include(":app")
