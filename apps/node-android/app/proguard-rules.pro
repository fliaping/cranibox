# Keep shell helper classes loaded directly by `app_process` (exact class names & signatures).
-keep class com.cranibox.android.shell.** { *; }
-keep class com.cranibox.android.core.helper.** { *; }
-keep class com.cranibox.android.core.bridge.** { *; }

# Keep Android manifest components intact.
-keep class com.cranibox.android.NodeApp { *; }
-keep class com.cranibox.android.MainActivity { *; }
-keep class com.cranibox.android.NodeService { *; }
-keep class com.cranibox.android.HelperProvider { *; }
-keep class com.cranibox.android.AgentOverlayService { *; }

# Keep kotlinx.serialization generated serializers and @Serializable models.
-keepattributes *Annotation*, InnerClasses, Signature
-keep,includedescriptorclasses class com.cranibox.android.api.** { *; }
-keep,includedescriptorclasses class com.cranibox.android.pico.** { *; }
-keepclassmembers class * {
    @kotlinx.serialization.SerialName <fields>;
}

# Hidden Android framework APIs invoked via reflection from the shell helper.
-dontwarn android.app.**
-dontwarn android.content.**
-dontwarn android.hardware.**
-dontwarn android.view.**
-dontwarn org.conscrypt.**
-dontwarn javax.annotation.**
