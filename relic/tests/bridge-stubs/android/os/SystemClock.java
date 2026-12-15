package android.os;
/**
 * A minimal stand-in for android.os.SystemClock, just enough for the game-bridge code to compile and run in
 * host tests.
 */
public final class SystemClock {public static long uptimeMillis(){return System.nanoTime()/1000000;}}
