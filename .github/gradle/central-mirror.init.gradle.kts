// Fetch Maven Central's files from Google's mirror of it.
val central = uri("https://repo.maven.apache.org/maven2/")
val mirror = uri("https://maven-central.storage-download.googleapis.com/maven2/")

settingsEvaluated {
    val useMirror = Action<ArtifactRepository> {
        if (this is MavenArtifactRepository && url == central) url = mirror
    }
    pluginManagement.repositories.configureEach(useMirror)
    dependencyResolutionManagement.repositories.configureEach(useMirror)
}
