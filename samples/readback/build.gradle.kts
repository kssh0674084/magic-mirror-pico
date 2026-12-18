plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}
android {
    compileSdk = 35
    ndkVersion = "27.2.12479018"
    namespace = "com.bytedance.pico.secure_mr_demo.readback"
    defaultConfig {
        minSdk = 34
        targetSdk = 35
        versionCode = 2
        versionName = "v1.0.1"
        applicationId = "com.bytedance.pico.secure_mr_demo.readback"
        externalNativeBuild {
            cmake {
                arguments.add("-DANDROID_STL=c++_shared")
                arguments.add("-DANDROID_USE_LEGACY_TOOLCHAIN_FILE=OFF")
                // 离线构建：使用仓库内置的 nlohmann_json，避免 CMake FetchContent 访问 github.com
                arguments.add("-DFETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON=${rootDir}/external/nlohmann_json")
            }
            ndk {
                abiFilters.add("arm64-v8a")
            }
        }
    }
    lint {
        disable.add("ExpiredTargetSdkVersion")
    }
    buildFeatures {
        prefab = true
        viewBinding = true
    }
    buildTypes {
        debug {
            isDebuggable = true
            isJniDebuggable = true
        }
        release {
            isDebuggable = false
            isJniDebuggable = false
        }
    }
    flavorDimensions += "version"
    productFlavors {
        create("readback_cpu") {
            dimension = "version"
        }
    }
    externalNativeBuild {
        cmake {
            version = "3.22.1"
            path("CMakeLists.txt")
        }
    }
    sourceSets {
        getByName("main") {
            manifest.srcFile("AndroidManifest.xml")
            java.srcDirs("src/main/java")
        }
    }
    packaging {
        jniLibs {
            keepDebugSymbols.add("**.so")
        }
    }
    kotlinOptions {
        jvmTarget = "1.8"
    }
}
dependencies {
//    implementation("com.android.support:appcompat-v7:28.0.0")
//    implementation("androidx.activity:activity-ktx:1.11.0")
    implementation("androidx.appcompat:appcompat:1.7.0")
}
