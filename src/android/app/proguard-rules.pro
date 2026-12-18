# The progress callback native code looks up by name (runtime/app/android.cpp)
-keepclassmembers class io.github.giacomozama.liveandrecompiled.Progress {
    void report(long, long, java.lang.String);
}
