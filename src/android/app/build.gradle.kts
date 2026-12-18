// The app. Gradle properties, all optional:
//   sdlJava      SDL's Java sources (org.libsdl.app), from the SDL the game is built with: the Android build's
//                _deps/sdl3-src/android-project/app/src/main/java, which is the default
//   nativeLibs   a folder with arm64-v8a/libmain.so to put in the APK (a developer build); without it the APK has no
//                native code, the base APK the release ships
//   fontAssets   a folder with fonts/Trebucbd.ttf (Trebuchet MS Bold, the game's text font) to add to the APK's assets
//                (a developer build: the release's APK builder puts the font in itself)
//   versionName, versionCode
//   signWithDebugKey  sign the release APK with Gradle's debug key, so it installs (tools/build.sh --release); without
//                it the release APK is unsigned, as the APK builder takes it
plugins {
    id("com.android.application")
}

val repo = rootDir.resolve("../..").canonicalFile
val sdlJava = (findProperty("sdlJava") as String?)?.let(::file)
    ?: repo.resolve("out/build/zig-android/obj/_deps/sdl3-src/android-project/app/src/main/java")
val nativeLibs = (findProperty("nativeLibs") as String?)?.let(::file)
val fontAssets = (findProperty("fontAssets") as String?)?.let(::file)

layout.buildDirectory.set(repo.resolve("out/build/android/app"))

android {
    namespace = "io.github.giacomozama.liveandrecompiled"
    compileSdk = 37

    defaultConfig {
        applicationId = "io.github.giacomozama.liveandrecompiled"
        minSdk = 28
        targetSdk = 37
        versionCode = (findProperty("versionCode") as String?)?.toInt() ?: 1
        versionName = (findProperty("versionName") as String?) ?: "dev"
        ndk { abiFilters += "arm64-v8a" }
    }

    sourceSets["main"].java.directories.add(sdlJava.path)
    if (fontAssets != null) sourceSets["main"].assets.directories.add(fontAssets.path)
    if (nativeLibs != null) sourceSets["main"].jniLibs.directories.add(nativeLibs.path)

    buildTypes {
        release {
            isMinifyEnabled = true
            isShrinkResources = true
            // SDL's own rules, from the same SDL tree as its Java sources, and ours
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"),
                sdlJava.resolve("../../../proguard-rules.pro"), "proguard-rules.pro")
            if (hasProperty("signWithDebugKey")) signingConfig = signingConfigs.getByName("debug")
        }
    }

    // libmain.so stays stored and page aligned in the APK, mapped from there rather than unpacked at install
    packaging {
        jniLibs.useLegacyPackaging = false
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_21
        targetCompatibility = JavaVersion.VERSION_21
    }

    lint {
        abortOnError = false
        checkReleaseBuilds = false
    }
}

tasks.named("preBuild") {
    doFirst {
        check(sdlJava.resolve("org/libsdl/app/SDLActivity.java").exists()) {
            "SDL's Java sources are missing at $sdlJava: build the Android port first, or set -PsdlJava"
        }
    }
}
