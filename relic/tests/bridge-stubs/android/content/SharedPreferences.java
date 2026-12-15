package android.content;
import java.util.Map;
/**
 * A minimal stand-in for android.content.SharedPreferences, just enough for the game-bridge code to compile and run in
 * host tests.
 */
public interface SharedPreferences {
 boolean contains(String key);Map<String,?> getAll();Editor edit();
 interface Editor{Editor putLong(String key,long value);Editor remove(String key);boolean commit();void apply();}
}
