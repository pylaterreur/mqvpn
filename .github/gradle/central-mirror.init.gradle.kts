// Init script for the builds of android-repro.yml: look up Maven Central's
// files on Google's mirror of it first.
//
// Maven Central answers some GitHub-hosted runners with 429 Too Many Requests
// (their shared address is over its rate limit), for every request while the
// job runs. Gradle retries twice, then gives up on the repository and reports
// the first plugin it looks up there as not found, so the gate failed whatever
// the change under test. The mirror serves the same files. It goes right
// before Maven Central, which stays as the fallback for a file the mirror does
// not have yet. release.yml compares the APK built here with the one it
// publishes, which is built from Maven Central, so a file that differed would
// stop the release rather than reach it.

settingsEvaluated {
    for (repos in listOf(pluginManagement.repositories, dependencyResolutionManagement.repositories)) {
        val central = repos.findByName(ArtifactRepositoryContainer.DEFAULT_MAVEN_CENTRAL_REPO_NAME) ?: continue
        val mirror = repos.maven {
            name = "MavenCentralMirror"
            url = uri("https://maven-central.storage-download.googleapis.com/maven2/")
        }
        repos.remove(mirror)
        repos.add(repos.indexOf(central), mirror)
    }
}
