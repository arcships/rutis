// Embedded rutis Host and native binary Channel FFI bindings (jvm) over librutis_ffi.
plugins {
    kotlin("jvm")
    kotlin("plugin.serialization")
}

kotlin {
    jvmToolchain(17)
    compilerOptions {
        optIn.addAll(
            "kotlinx.serialization.ExperimentalSerializationApi",
        )
    }
}

dependencies {
    api("org.jetbrains.kotlinx:kotlinx-coroutines-core:1.10.2")
    api("org.jetbrains.kotlinx:kotlinx-serialization-core:1.9.0")
    api("org.jetbrains.kotlinx:kotlinx-serialization-json:1.9.0")
    api("net.java.dev.jna:jna:5.15.0")

    testImplementation(kotlin("test"))
    testImplementation("org.junit.jupiter:junit-jupiter:5.11.4")
    testRuntimeOnly("org.junit.platform:junit-platform-launcher:1.11.4")
}

fun rutisFfiLibrary(): String? {
    System.getenv("RUTIS_FFI_LIB")?.takeIf { it.isNotEmpty() }?.let { return it }
    val os = System.getProperty("os.name").lowercase()
    val libName = when {
        os.contains("mac") || os.contains("darwin") -> "librutis_ffi.dylib"
        os.contains("win") -> "rutis_ffi.dll"
        else -> "librutis_ffi.so"
    }
    val cargoTarget = System.getenv("CARGO_TARGET_DIR")?.takeIf { it.isNotEmpty() }
    if (cargoTarget != null) {
        for (profile in listOf("release", "debug")) {
            val f = file("$cargoTarget/$profile/$libName")
            if (f.isFile) return f.canonicalPath
        }
    }
    return listOf("target/release/$libName", "target/debug/$libName")
        .map { rootProject.projectDir.resolve("../../$it") }
        .firstOrNull { it.isFile }
        ?.canonicalPath
}

tasks.test {
    useJUnitPlatform()
    val repoRoot = rootProject.projectDir.resolve("../..")
    systemProperty("rutis.repo", repoRoot.canonicalPath)
    environment("PYTHONPATH", repoRoot.resolve("python/rutis").canonicalPath)
    rutisFfiLibrary()?.let { environment("RUTIS_FFI_LIB", it) }
}
