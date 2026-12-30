import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    id("com.android.library") version "8.13.2"
    id("org.jetbrains.kotlin.android") version "2.2.21"
}

val kovaRoot = providers.gradleProperty("kovaSourceRoot")
    .map { file(it) }.getOrElse(projectDir.resolve("../..").canonicalFile)
val kovaAssets = providers.gradleProperty("kovaAssets")
val kovaUiLibs = providers.gradleProperty("kovaUiLibRoot")
val kovaBuildDir = providers.gradleProperty("kovaBuildDir")
val kovaNativeDir = providers.gradleProperty("kovaNativeDir")
if (kovaBuildDir.isPresent) layout.buildDirectory.set(file(kovaBuildDir.get()))

android {
    namespace = "org.kova.ui"
    compileSdk = 36
    buildToolsVersion = providers.gradleProperty("kovaBuildToolsVersion").getOrElse("36.0.0")
    ndkVersion = providers.gradleProperty("kovaNdkVersion").getOrElse("27.2.12479018")

    defaultConfig {
        minSdk = 28
        consumerProguardFiles("consumer-rules.pro")
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
        ndk {
            abiFilters += listOf("arm64-v8a", "x86_64")
        }
        externalNativeBuild.cmake {
            arguments += listOf("-DKOVA_SOURCE_ROOT=${kovaRoot.absolutePath}",
                "-DANDROID_WEAK_API_DEFS=ON", "-DANDROID_STL=c++_shared")
            if (kovaUiLibs.isPresent) arguments += "-DKOVA_ANDROID_UI_LIB_ROOT=${file(kovaUiLibs.get())}"
        }
    }

    externalNativeBuild.cmake {
        path = file("CMakeLists.txt")
        version = "3.22.1"
        if (kovaNativeDir.isPresent) buildStagingDirectory = file(kovaNativeDir.get())
    }

    sourceSets {
        if (kovaAssets.isPresent) getByName("main").assets.srcDir(kovaAssets.get())
    }

    buildFeatures { prefabPublishing = true }
    prefab {
        create("kova_android") { headers = kovaRoot.resolve("include").absolutePath }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

kotlin.compilerOptions.jvmTarget = JvmTarget.JVM_17

dependencies {
    api("com.google.android.material:material:1.13.0")
    implementation("androidx.core:core-ktx:1.15.0")
    implementation("androidx.activity:activity-ktx:1.9.3")
    testImplementation("junit:junit:4.13.2")
    androidTestImplementation("androidx.test:runner:1.7.0")
    androidTestImplementation("androidx.test.ext:junit:1.3.0")
}
