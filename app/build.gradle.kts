import java.io.FileInputStream
import java.util.Properties

plugins {
    id("com.android.application")
}

val keystorePropsFile = rootProject.file("release.properties")
val keystoreProps = Properties()
if (keystorePropsFile.exists()) {
    FileInputStream(keystorePropsFile).use { keystoreProps.load(it) }
}
val hasValidSigningProps = keystorePropsFile.exists() &&
    listOf("storeFile", "storePassword", "keyAlias", "keyPassword").all { key ->
        keystoreProps[key] != null
    }

android {
    namespace = "com.example.cn"
    compileSdk = 36

    lint {
        checkReleaseBuilds = false
    }

    signingConfigs {
        if (hasValidSigningProps) {
            create("release") {
                storeFile = rootProject.file(keystoreProps["storeFile"] as String)
                storePassword = keystoreProps["storePassword"] as String
                keyAlias = keystoreProps["keyAlias"] as String
                keyPassword = keystoreProps["keyPassword"] as String
            }
        }
    }

    defaultConfig {
        applicationId = "com.example.cn"
        // Android 8.0+ (API 26): matches verified Bionic/libc++ baseline; no post-26 NDK symbols used.
        minSdk = 26
        targetSdk = 36
        versionCode = 1
        versionName = "1.0"

        externalNativeBuild {
            cmake {
                // Static libc++: single self-contained libtoybrowser.so (no bundled libc++_shared.so).
                arguments += listOf("-DANDROID_STL=c++_static")
                // Set toyArm64Only=true in gradle.properties to ~3x faster on-device phone builds.
                val targetAbis = if (providers.gradleProperty("toyArm64Only").orNull == "true") {
                    listOf("arm64-v8a")
                } else {
                    listOf("arm64-v8a", "armeabi-v7a", "x86_64")
                }
                abiFilters += targetAbis
            }
        }
    }

    // Deliberately do NOT pin ndkVersion / cmake.version: Code on the Go (C-r-1102-1744) and
    // Android Studio resolve whichever compatible NDK (r27+) / CMake (3.22.1+) is installed locally.
    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    sourceSets {
        named("main") {
            // Guard against stale template fragments left on disk when cn.7z was previously
            // unpacked into the same project folder (ZIP overlay does not delete extra files).
            java.exclude("com/example/cn/ui/**")
        }
    }

    buildTypes {
        release {
            if (hasValidSigningProps) {
                signingConfig = signingConfigs.getByName("release")
            }
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
        }
    }

    packaging {
        jniLibs {
            useLegacyPackaging = false
        }
    }
}

tasks.withType<JavaCompile> {
    options.compilerArgs.add("-Xlint:all")
}

// Zero third-party Java dependencies: UI uses only android.* framework widgets, and TLS uses the
// OS Conscrypt SSLSocket via javax.net.ssl. This avoids Code on the Go local-Maven version pins.
dependencies {
}
