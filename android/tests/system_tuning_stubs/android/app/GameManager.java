package android.app;
public class GameManager {
    public static final int GAME_MODE_UNSUPPORTED = 0;
    public static final int GAME_MODE_STANDARD = 1;
    public static final int GAME_MODE_PERFORMANCE = 2;
    public static final int GAME_MODE_BATTERY = 3;
    public int mode = GAME_MODE_STANDARD;
    public int queries;
    public GameState lastState;
    public int stateCalls;
    public boolean throwOnSetState;
    public int getGameMode() {
        if (android.os.Build.VERSION.SDK_INT < 31) throw new NoClassDefFoundError("android/app/GameManager before API 31");
        queries++;
        return mode;
    }
    public void setGameState(GameState state) {
        if (android.os.Build.VERSION.SDK_INT < 33) throw new NoClassDefFoundError("android/app/GameState before API 33");
        if (throwOnSetState) throw new RuntimeException("stubbed setGameState failure");
        lastState = state;
        stateCalls++;
    }
}
