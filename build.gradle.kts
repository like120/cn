// Top-level build file shared by all modules.
plugins {
    id("com.android.application") version "9.3.1" apply false
}

tasks.register<Delete>("clean") {
    delete(rootProject.layout.buildDirectory)
}
