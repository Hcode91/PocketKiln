package android.content;
/**
 * A minimal stand-in for android.content.Context, just enough for the game-bridge code to compile and run in
 * host tests.
 */
public abstract class Context {
 public static final int MODE_PRIVATE=0;
 public abstract String getPackageName();
 public abstract SharedPreferences getSharedPreferences(String name,int mode);
}
