# The desktop client starts this entry point directly through app_process.
-keep,allowoptimization class com.ysbing.audioshare.Main {
    public static void main(java.lang.String[]);
}

-keep,allowoptimization class com.ysbing.audioshare.OboeOutput {
    native <methods>;
}
