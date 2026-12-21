// Muxer MPEG-TS pur Kotlin/JVM : aucune dépendance Android, testable sur PC.
plugins {
    id("org.jetbrains.kotlin.jvm")
}

java {
    sourceCompatibility = JavaVersion.VERSION_17
    targetCompatibility = JavaVersion.VERSION_17
}
kotlin { compilerOptions { jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17) } }

dependencies {
    testImplementation(kotlin("test"))
    testImplementation("junit:junit:4.13.2")
}

tasks.test {
    // Les fichiers de test générés par ffmpeg sont écrits ici.
    systemProperty("zu.testdir", layout.buildDirectory.dir("tsmux-test").get().asFile.absolutePath)
    testLogging { events("passed", "skipped", "failed"); showStandardStreams = true }
}
