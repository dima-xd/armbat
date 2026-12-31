import org.gradle.api.DefaultTask
import org.gradle.api.file.ConfigurableFileCollection
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.InputFiles
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.TaskAction
import org.gradle.process.ExecOperations
import javax.inject.Inject

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.plugin.compose")
}

val fdroidBuild = (project.findProperty("armbatFdroid") as String?) == "true"

android {
    namespace = "dev.armbat"
    compileSdk = 36
    buildToolsVersion = "36.0.0"
    ndkVersion = "29.0.13113456"

    dependenciesInfo {
        includeInApk = false
        includeInBundle = false
    }

    defaultConfig {
        applicationId = "com.generaidischarge.gangstarrio"
        // 10 for the small handhelds (30 Dec); what is newer is asked for by version where it is used
        minSdk = 29
        targetSdk = 36
        versionCode = 10
        versionName = "1.0.2"
        ndk {
            abiFilters += "arm64-v8a"
        }
        // The channel the APK is built for: a tag is a release, a branch build is
        // a nightly, and the same source produces both. It is the updater's
        // default, not its rule: the user can pick the other channel in Settings,
        // and the build id (empty for a release) is what a nightly is compared
        // against.
        val channel = (project.findProperty("armbatChannel") as String?) ?: "release"
        val buildId = (project.findProperty("armbatBuildId") as String?) ?: ""
        buildConfigField("String", "CHANNEL", "\"$channel\"")
        buildConfigField("String", "BUILD_ID", "\"$buildId\"")
        buildConfigField("boolean", "FDROID_BUILD", fdroidBuild.toString())
        externalNativeBuild {
            cmake {
                targets += listOf("armbat_jni", "guestsdk")
                arguments += listOf(
                    "-DANDROID_STL=c++_static",
                    "-DANDROID_ARM_NEON=ON",
                    "-DARMBAT_GUEST_RUNTIME_BIONIC=ON",
                    // The runtime reports the APK version in its log; Gradle owns
                    // the number so there is no second copy to drift.
                    "-DARMBAT_VERSION_NAME=$versionName",
                    "-DARMBAT_VERSION_CODE=$versionCode",
                    // A warning in the container's own sources is an error only
                    // when asked for: -ParmbatWerror=true is the CI gate, a local
                    // build stays readable.
                    "-DARMBAT_WERROR=" +
                        if ((project.findProperty("armbatWerror") as String?) == "true") {
                            "ON"
                        } else {
                            "OFF"
                        },
                )
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("../CMakeLists.txt")
            version = "3.31.6"
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    buildFeatures {
        compose = true
        // The update channel and the commit a nightly was built from reach the
        // application through BuildConfig.
        buildConfig = true
    }

    // The container's android.app.NativeActivity is compiled and dexed on its own
    // (see dexGuestPlatform below): the class has to be defined by the guest
    // class loader and has to keep the platform name, so it cannot live in the
    // application's own dex.
    sourceSets["main"].assets.srcDir(layout.buildDirectory.dir("platform").get().asFile)

    signingConfigs {
        // The upload key comes from the environment and is never in the tree.
        // Without it the release build is left unsigned instead of failing.
        val keystore = System.getenv("ANDROID_KEYSTORE")
        if (keystore != null) {
            create("release") {
                storeFile = file(keystore)
                storePassword = System.getenv("KEYSTORE_PASSWORD")
                keyAlias = System.getenv("KEYSTORE_ALIAS")
                keyPassword = System.getenv("KEY_PASSWORD")
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.findByName("release")
            // Rio dev builds: debuggable so `adb shell run-as` can swap the
            // game's files in place for live fixing without a reinstall.
            // Pass -PrioDev=false for a final player build.
            isDebuggable = ((project.findProperty("rioDev") as String?) ?: "true") == "true"
        }
        // A debug build installs beside the release one instead of replacing it:
        // its own package means its own data directory and its own library, so a
        // guest imported for testing never touches the real library.
        //
        // The process is not debuggable, deliberately. A guest that runs inside
        // a debuggable process is not what a device ever runs, and an
        // application's own anti-tamper code is entitled to answer that
        // question: Debug.isDebuggerConnected() reports a debuggable process,
        // and at least one shipped anti-cheat ends the process a few minutes
        // after seeing it. Pass -ParmbatDebuggable=true to keep a debuggable
        // container when the container itself is what is being debugged.
        debug {
            applicationIdSuffix = ".debug"
            isDebuggable = (project.findProperty("armbatDebuggable") as String?) == "true"
        }
    }

    // Only one question: does anything here use what Android 10 does not have yet?
    lint {
        checkOnly += listOf("NewApi", "InlinedApi")
        abortOnError = false
        checkReleaseBuilds = false
        textReport = true
    }

    packaging {
        jniLibs {
            useLegacyPackaging = false
        }
    }
}

// Removing a permission is a manifest merge operation, not a buildConfigField:
// the overlay is added last, so it wins over the main manifest.
androidComponents {
    onVariants { variant ->
        if (fdroidBuild) {
            variant.sources.manifests.addStaticManifestFile("src/fdroid/AndroidManifest.xml")
        }
    }
}

// The guest's window manager inherits from the platform's WindowManagerImpl so
// that the framework can still cast it in Window.setWindowManager. That class is
// public at runtime but hidden from android.jar, so its declaration is compiled
// here for the compiler only and never packaged into the APK.
val compileHiddenPlatformStubs = tasks.register<JavaCompile>("compileHiddenPlatformStubs") {
    source = fileTree("stubs") { include("**/*.java") }
    classpath = files(androidComponents.sdkComponents.bootClasspath)
    destinationDirectory.set(layout.buildDirectory.dir("hidden-platform-stubs/classes"))
    options.compilerArgs.add("-nowarn")
}

val hiddenPlatformStubs = tasks.register<Jar>("hiddenPlatformStubs") {
    from(compileHiddenPlatformStubs.map { it.destinationDirectory })
    archiveFileName.set("hidden-platform-stubs.jar")
    destinationDirectory.set(layout.buildDirectory.dir("hidden-platform-stubs"))
}

dependencies {
    compileOnly(files(hiddenPlatformStubs))
    val composeBom = platform("androidx.compose:compose-bom:2025.09.00")
    implementation(composeBom)
    implementation("androidx.activity:activity-compose:1.10.0")
    implementation("androidx.compose.foundation:foundation")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.ui:ui")
    implementation("androidx.core:core-ktx:1.13.1")
    // Rebuilds an archive's dex with its hardcoded storage paths replaced;
    // see GuestDex for why a byte patch is not enough.
    implementation("com.android.tools.smali:smali-dexlib2:3.0.3")
    implementation("com.google.guava:guava:32.0.1-android")
    testImplementation("junit:junit:4.13.2")
}

// platform/src is compiled against android.jar and dexed separately: the guest
// class loader must define android.app.NativeActivity itself, and the class has
// to carry the platform name, so it cannot ship in the application's own dex.
val platformClassesDir = layout.buildDirectory.dir("platform-classes")

val compileGuestPlatform = tasks.register<JavaCompile>("compileGuestPlatform") {
    source = rootProject.fileTree("platform/src") { include("**/*.java") }
    classpath = files(androidComponents.sdkComponents.bootClasspath)
    destinationDirectory.set(platformClassesDir)
    options.release.set(17)
}

val dexGuestPlatform = tasks.register<DexGuestPlatformTask>("dexGuestPlatform") {
    dependsOn(compileGuestPlatform)

    // Resolved while the project is still available: the configuration cache
    // replays the action without one.
    val sdk = androidComponents.sdkComponents
    val buildTools = android.buildToolsVersion
    platformClasses.from(platformClassesDir)
    bootClasspath.from(sdk.bootClasspath)
    d8Jar.set(sdk.sdkDirectory.map { it.file("build-tools/$buildTools/lib/d8.jar") })
    outputDirectory.set(layout.buildDirectory.dir("platform"))
}

tasks.named("preBuild").configure {
    dependsOn(dexGuestPlatform)
}

/**
 * Dexes the guest's platform classes with the SDK's d8.
 *
 * A task class rather than a JavaExec with a doFirst: an action that reads
 * `androidComponents` or a file tree at execution time cannot be replayed from
 * the configuration cache, and the dexer is the one task here that needs the
 * SDK's own tool.
 */
abstract class DexGuestPlatformTask : DefaultTask() {

    @get:InputFiles
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val platformClasses: ConfigurableFileCollection

    @get:InputFiles
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val bootClasspath: ConfigurableFileCollection

    @get:InputFile
    abstract val d8Jar: RegularFileProperty

    @get:OutputDirectory
    abstract val outputDirectory: DirectoryProperty

    @get:Inject
    abstract val exec: ExecOperations

    @TaskAction
    fun dex() {
        val out = outputDirectory.get().asFile
        out.deleteRecursively()
        out.mkdirs()
        // d8 needs one file from the boot classpath: the platform's android.jar.
        val androidJar = bootClasspath.files.first { it.name == "android.jar" }
        exec.javaexec {
            classpath(d8Jar)
            mainClass.set("com.android.tools.r8.D8")
            args(
                "--release", "--min-api", "31",
                "--lib", androidJar.absolutePath,
                "--output", out.absolutePath,
            )
            // `files` of a collection built from a directory is the directory
            // itself; asFileTree is what expands it into the .class entries.
            args(platformClasses.asFileTree.files.map { it.absolutePath })
        }
        // The guest class loader opens the asset by this name, and d8 only ever
        // writes classes.dex.
        val dex = out.resolve("classes.dex")
        check(dex.renameTo(out.resolve("guestplatform.dex"))) {
            "d8 did not produce classes.dex"
        }
    }
}
