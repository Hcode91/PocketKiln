package tv.ouya.sdk;
/**
 * A minimal stand-in for tv.ouya.sdk.OuyaUnityActivity, just enough for the game-bridge code to compile and run in
 * host tests.
 */
public class OuyaUnityActivity extends android.app.Activity {
    public final java.util.List<String> events=new java.util.ArrayList<>();
    private void dispatchKeyEventNative(int player,int key,int action){events.add("key:"+player+":"+key+":"+action);}
    private void dispatchGenericMotionEventNative(int player,int axis,float value){events.add("axis:"+player+":"+axis+":"+value);}
    public String getPackageName(){return "com.juicybeast.KnightmareTower";}
    public android.content.SharedPreferences getSharedPreferences(String n,int mode){return null;}
}
