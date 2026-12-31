plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.android)
    alias(libs.plugins.kotlin.compose)
    alias(libs.plugins.kotlin.serialization)
}

android {
    namespace = "com.cranibox.android"
    compileSdk = 35
    buildToolsVersion = "35.0.0"

    defaultConfig {
        applicationId = "com.cranibox.node"
        minSdk = 31
        targetSdk = 35
        versionCode = 12
        versionName = System.getenv("CRANIBOX_BUILD_VERSION")?.takeIf { it.isNotBlank() } ?: "1.3.3"
        ndk { abiFilters += "arm64-v8a" }
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
    }

    signingConfigs {
        val envKeystore = System.getenv("CRANIBOX_ANDROID_KEYSTORE")?.takeIf { it.isNotBlank() }
        val localPinned = file("${System.getProperty("user.home")}/.config/cranibox-release/android-signing.jks")
        val keystoreFile = when {
            envKeystore != null -> file(envKeystore)
            localPinned.isFile -> localPinned
            else -> null
        }
        val resolvedStorePass = System.getenv("CRANIBOX_ANDROID_STORE_PASSWORD")?.takeIf { it.isNotBlank() } ?: "android"
        val resolvedAlias = System.getenv("CRANIBOX_ANDROID_KEY_ALIAS")?.takeIf { it.isNotBlank() } ?: "androiddebugkey"
        val resolvedKeyPass = System.getenv("CRANIBOX_ANDROID_KEY_PASSWORD")?.takeIf { it.isNotBlank() } ?: "android"

        getByName("debug") {
            if (keystoreFile != null && keystoreFile.isFile) {
                storeFile = keystoreFile
                storePassword = resolvedStorePass
                keyAlias = resolvedAlias
                keyPassword = resolvedKeyPass
            }
        }
        if (keystoreFile != null && keystoreFile.isFile) {
            create("release") {
                storeFile = keystoreFile
                storePassword = resolvedStorePass
                keyAlias = resolvedAlias
                keyPassword = resolvedKeyPass
            }
        }
    }

    buildTypes {
        getByName("debug") {
            signingConfig = signingConfigs.getByName("debug")
        }
        release {
            // R8 shrinking removes unused Compose/OkHttp/MLKit classes; proguard-rules.pro keeps
            // the shell helper (`app_process` entry point) and @Serializable models verbatim.
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro",
            )
            signingConfig = signingConfigs.findByName("release") ?: signingConfigs.getByName("debug")
        }
    }

    buildFeatures {
        compose = true
        buildConfig = true
    }

    lint {
        lintConfig = file("lint.xml")
        // Compose / lifecycle lint detectors shipped with BOM 2025.08 are compiled
        // against a newer Kotlin analysis API than AGP 8.7's lint ("Found class
        // KaSimpleVariableAccessCall, but interface was expected"). Keep the rest
        // of lint enabled; these checks can return when AGP is upgraded.
        disable += setOf(
            "AutoboxingStateCreation",
            "AutoboxingStateValueProperty",
            "ComposableLambdaParameterNaming",
            "ComposableNaming",
            "CompositionLocalNaming",
            "CoroutineCreationDuringComposition",
            "FlowOperatorInvokedInComposition",
            "FrequentlyChangingValue",
            "MutableCollectionMutableState",
            "NullSafeMutableLiveData",
            "OpaqueUnitKey",
            "ProduceStateDoesNotAssignValue",
            "RememberInComposition",
            "RememberReturnType",
            "StateFlowValueCalledInComposition",
            "UnrememberedAnimatable",
            "UnrememberedMutableState",
            "UnrememberedState",
        )
    }

    packaging {
        // libcranibox.so is an executable: it must be extracted to the native library
        // directory, the only app directory Android lets the app execute from.
        jniLibs.useLegacyPackaging = true
        jniLibs.keepDebugSymbols += "**/libcranibox.so"
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
}

val verifyNative by tasks.registering {
    val cranibox = layout.projectDirectory.file("src/main/jniLibs/arm64-v8a/libcranibox.so")
    val picoclaw = layout.projectDirectory.file("src/main/jniLibs/arm64-v8a/libpicoclaw.so")
    inputs.file(cranibox)
    inputs.file(picoclaw)
    doLast {
        check(cranibox.asFile.isFile) { "Build the Android node first: ./build-native.sh" }
        check(picoclaw.asFile.isFile) { "Build PicoClaw first: ./build-native.sh" }
    }
}
// Compile and unit tests do not need the native node; packaging and lint-on-APK do.
listOf("mergeDebugNativeLibs", "mergeReleaseNativeLibs", "assembleDebug", "assembleRelease", "lintDebug", "lintRelease").forEach { name ->
    tasks.matching { it.name == name }.configureEach { dependsOn(verifyNative) }
}

val legalAssets by tasks.registering(Copy::class) {
    from(rootProject.file("NOTICE"), rootProject.file("../../LICENSE"), rootProject.file("THIRD_PARTY_LICENSES"))
    into(layout.buildDirectory.dir("generated/legalAssets"))
}
android.sourceSets.getByName("main").assets.srcDir(layout.buildDirectory.dir("generated/legalAssets"))
tasks.named("preBuild") { dependsOn(legalAssets) }

dependencies {
    implementation(project(":core"))
    implementation(libs.kotlinx.coroutines.android)
    implementation(libs.kotlinx.serialization.json)
    implementation(libs.okhttp)
    implementation(platform(libs.androidx.compose.bom))
    implementation(libs.androidx.compose.ui)
    implementation(libs.androidx.compose.ui.tooling.preview)
    implementation(libs.androidx.compose.material3)
    implementation(libs.androidx.activity.compose)
    implementation(libs.androidx.navigation.compose)
    implementation(libs.androidx.lifecycle.runtime.compose)
    implementation(libs.androidx.lifecycle.viewmodel.compose)
    implementation(libs.androidx.window)
    implementation(libs.androidx.camera.core)
    implementation(libs.androidx.camera.camera2)
    implementation(libs.androidx.camera.lifecycle)
    implementation(libs.androidx.camera.view)
    implementation(libs.mlkit.barcode.scanning)
    debugImplementation(libs.androidx.compose.ui.tooling)
    testImplementation(libs.junit)
    testImplementation(libs.kotlin.test)
    testImplementation(libs.kotlinx.coroutines.test)
    testImplementation(libs.kotlinx.serialization.json)
}
