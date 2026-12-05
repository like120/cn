# JNI entry points invoked from Java (ToyEngine) and from native code via GetMethodID (ToyTlsSocket).
-keep class com.example.cn.ToyEngine { *; }
-keep class com.example.cn.ToyTlsSocket { *; }
-keepclasseswithmembernames,includedescriptorclasses class * {
    native <methods>;
}

# Preserve stack frames for native/JNI crash diagnostics.
-keepattributes SourceFile,LineNumberTable
