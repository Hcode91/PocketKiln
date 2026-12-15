package android.util;
/**
 * A minimal stand-in for android.util.Log, just enough for the game-bridge code to compile and run in
 * host tests.
 */
public final class Log{public static int e(String tag,String message,Throwable error){return 0;}public static int w(String tag,String message,Throwable error){return 0;}}
