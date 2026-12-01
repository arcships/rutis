import java.util.Properties

// The SDK: Kotlin Multiplatform with two targets sharing one source tree
// (src/shared, pure Kotlin on the JDK APIs ART has; src/jvmMain adds the
// jvm-only local channels and the test entry Rutis.serve): jvm (JDK 17; the desktop test entry Rutis.serve and the
// conformance tests) and android (API 29+). The android target is configured
// only where an Android SDK is installed (ANDROID_HOME, ANDROID_SDK_ROOT, or
// sdk.dir in local.properties), so that the jvm target builds and tests
// without one.
val androidSdk: Boolean = run {
    val local = rootProject.file("local.properties")
    val fromFile = if (local.exists()) {
        Properties().apply { local.inputStream().use { load(it) } }.getProperty("sdk.dir")
    } else {
        null
    }
    listOfNotNull(fromFile, System.getenv("ANDROID_HOME"), System.getenv("ANDROID_SDK_ROOT"))
        .any { file(it).resolve("platforms").isDirectory }
}

plugins {
    kotlin("multiplatform")
    kotlin("plugin.serialization")
    id("com.google.devtools.ksp")
    id("com.android.library") apply false
    id("com.vanniktech.maven.publish")
    id("org.jetbrains.kotlinx.binary-compatibility-validator")
    // The controlled-scheduling tests (#630): `frayTest` runs what is tagged
    // FrayTest; the jvm tests themselves are unchanged.
    id("org.pastalab.fray.gradle")
}

// Fray configures the task named in `testTask` with its agent; a task named
// `test` collides with the Kotlin/Android target and broke every Gradle build,
// so the controlled-scheduling task has its own name.
fray {
    testTask = "frayTest"
}

if (androidSdk) {
    apply(plugin = "com.android.library")
}

// Fray configures the task named in `testTask` with its agent; `test` collides
// with a Kotlin/Android target, so the controlled-scheduling task is its own.
tasks.register<Test>("frayTest") {
    val jvm = tasks.named<Test>("jvmTest")
    testClassesDirs = jvm.get().testClassesDirs
    classpath = jvm.get().classpath
    useJUnitPlatform()
}

kotlin {
    jvmToolchain(17)
    jvm {
        testRuns["test"].executionTask.configure {
            useJUnitPlatform {
                // Fray's controlled-scheduling tests are for `frayTest` (#630).
                excludeTags("FrayTest")
            }
            // Tests that start sessions in this process: a hung one fails
            // instead of holding the build.
            systemProperty("junit.jupiter.execution.timeout.default", "120s")
            // rutis-host test for the testing tool: RUTIS_HOST, else the
            // repository's debug build (`cargo build -p rutis-host`).
            (System.getenv("RUTIS_HOST")?.takeIf { it.isNotEmpty() }
                ?: rootProject.projectDir.resolve("../../target/debug/rutis-host").takeIf { it.isFile }?.canonicalPath)
                ?.let { environment("RUTIS_HOST", it) }
        }
    }
    if (androidSdk) {
        androidTarget {
            publishLibraryVariants("release")
        }
    }
    compilerOptions {
        freeCompilerArgs.add("-Xexpect-actual-classes")
        optIn.addAll(
            "kotlin.time.ExperimentalTime",
            "kotlin.uuid.ExperimentalUuidApi",
            "kotlinx.serialization.ExperimentalSerializationApi",
        )
    }
    sourceSets {
        val jvmMain by getting {
            kotlin.srcDir("src/shared/kotlin")
            dependencies {
                api("org.jetbrains.kotlinx:kotlinx-coroutines-core:1.10.2")
                api("org.jetbrains.kotlinx:kotlinx-serialization-core:1.9.0")
                api("org.jetbrains.kotlinx:kotlinx-serialization-json:1.9.0")
                // The WebSocket client of `dial:` (design K8).
                implementation("com.squareup.okhttp3:okhttp:5.3.2")
            }
        }
        val jvmTest by getting {
            kotlin.srcDir("../compatibility/v0.25.1")
            dependencies {
                // The testing tool, on rutis-host test (RUTIS_HOST below).
                implementation(project(":rutis-testing"))
                implementation(kotlin("test"))
                implementation("org.junit.jupiter:junit-jupiter:5.11.4")
                runtimeOnly("org.junit.platform:junit-platform-launcher:1.11.4")
                // Controlled thread scheduling (#630): @FrayTest, run by
                // `frayTest` with Fray's agent. The runtime classes are on
                // the classpath so JUnit can read the annotation here too.
                implementation("org.pastalab.fray:fray-junit:0.9.2")
                implementation("org.pastalab.fray:fray-core:0.9.2")
                implementation("org.pastalab.fray:fray-runtime:0.9.2")
            }
        }
        if (androidSdk) {
            val androidMain by getting {
                // The sources shared with the jvm target.
                kotlin.srcDir("src/shared/kotlin")
                dependencies {
                    api("org.jetbrains.kotlinx:kotlinx-coroutines-core:1.10.2")
                    api("org.jetbrains.kotlinx:kotlinx-serialization-core:1.9.0")
                    api("org.jetbrains.kotlinx:kotlinx-serialization-json:1.9.0")
                    // The WebSocket client of `dial:` (design K8).
                    implementation("com.squareup.okhttp3:okhttp:5.3.2")
                }
            }
            // The device tests of what only Android has (on an emulator:
            // `connectedAndroidTest`).
            val androidInstrumentedTest by getting {
                dependencies {
                    implementation(kotlin("test"))
                    implementation("androidx.test:runner:1.6.2")
                    implementation("androidx.test.ext:junit:1.2.1")
                }
            }
        }
    }
}

// The jvm tests define plugins: their method tables and proxies come from
// the processor, as in an application.
dependencies {
    add("kspJvmTest", project(":rutis-ksp"))
    if (androidSdk) add("kspAndroidAndroidTest", project(":rutis-ksp"))
}

if (androidSdk) {
    extensions.configure<com.android.build.gradle.LibraryExtension>("android") {
        namespace = "arcships.rutis"
        compileSdk = 34
        defaultConfig {
            minSdk = 29
            testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
            // Keeps the generated tables, proxies and what errors cross with
            // in applications that shrink (R8).
            consumerProguardFiles("consumer-rules.pro")
        }
        compileOptions {
            sourceCompatibility = JavaVersion.VERSION_17
            targetCompatibility = JavaVersion.VERSION_17
        }
    }
}

// The public API (SDK entry design §6, #692): `apiCheck` (part of `check`)
// compares it with api/, `apiDump` rewrites it. The jvm target's dump is
// api/jvm/rutis.api whether or not an Android SDK is installed (with one,
// the android target's is api/android/rutis.api), so a build without the
// android target checks the same file.
apiValidation {
    if (!androidSdk) apiDumpDirectory = "api/jvm"
}

// Maven Central (release.yml `maven`): io.github.arcships:rutis, with the
// jvm and android (release) variants; the android one only where an
// Android SDK is installed, which the release job checks. Credentials and
// the signing key come as Gradle properties (ORG_GRADLE_PROJECT_mavenCentralUsername,
// …Password, …signingInMemoryKey, …signingInMemoryKeyPassword); without a
// key nothing is signed, which only publishing needs.
mavenPublishing {
    publishToMavenCentral(automaticRelease = true)
    if (providers.gradleProperty("signingInMemoryKey").isPresent) signAllPublications()
}
