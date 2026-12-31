package io.github.qilin1066.captaintoad;

import android.app.GameManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Rect;
import android.hardware.display.DisplayManager;
import android.media.AudioManager;
import android.os.Bundle;
import android.os.PowerManager;
import android.view.Display;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import org.libsdl.app.SDLActivity;

public final class GameActivity extends SDLActivity {
    // The headphones came off: the sound would go on from the speaker, for everyone to hear.
    private final BroadcastReceiver unplugged = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) { pauseGame(); }
    };
    // A call can ring and be answered over the game, which stays in front.
    private int audioMode = AudioManager.MODE_NORMAL;
    private final AudioManager.OnModeChangedListener calls = mode -> {
        if (audioMode == AudioManager.MODE_NORMAL && mode != AudioManager.MODE_NORMAL) pauseGame();
        audioMode = mode;
    };
    private boolean listening;

    // The game's word (Display::set_picture_rate): the most pictures a second it shows, 0 for as many as the screen does.
    private static final int PICTURE_RATE = 0x8001;
    private int pictureRate;

    // SDL reads the screen's rate only when the surface changes, and the game spaces its pictures by it.
    private float screenRate;
    private final DisplayManager.DisplayListener screens = new DisplayManager.DisplayListener() {
        @Override public void onDisplayAdded(int display) {}
        @Override public void onDisplayRemoved(int display) {}
        @Override public void onDisplayChanged(int display) {
            Display screen = getDisplay();
            if (screen == null || screen.getDisplayId() != display || mSurface == null) return;
            float rate = screen.getRefreshRate();
            Rect picture = mSurface.getHolder().getSurfaceFrame(), whole = getWindowManager().getMaximumWindowMetrics().getBounds();
            if (Math.abs(rate - screenRate) < 0.5f || picture.isEmpty() || !mSurface.getHolder().getSurface().isValid()) return;
            screenRate = rate;
            nativeSetScreenResolution(picture.width(), picture.height(), whole.width(), whole.height(),
                getResources().getConfiguration().densityDpi / 160f, rate);
            onNativeResize();
        }
    };

    // The screen's own rate follows the game's where it can do so unseen: 60 pictures a second on a screen at 90 come
    // unevenly, and one at 120 only empties the battery.
    private void askPictureRate() {
        Surface surface = mSurface.getHolder().getSurface();
        if (surface.isValid()) surface.setFrameRate(pictureRate, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
    }

    @Override protected boolean onUnhandledMessage(int command, Object value) {
        if (command != PICTURE_RATE || !(value instanceof Integer)) return false;
        pictureRate = (Integer) value;
        if (mSurface != null) askPictureRate();
        return true;
    }

    // Asked by the game every few seconds (host/src/heat.cpp): the phone's battery saver is on, or the player chose
    // Android's battery mode for this game.
    public boolean savesPower() {
        PowerManager power = getSystemService(PowerManager.class);
        GameManager games = getSystemService(GameManager.class);
        return power != null && power.isPowerSaveMode() || games != null && games.getGameMode() == GameManager.GAME_MODE_BATTERY;
    }

    // The game's menu, under which it stands still (menu.cpp knows the key; a menu already open stays).
    private static void pauseGame() {
        onNativeKeyDown(KeyEvent.KEYCODE_MEDIA_PAUSE);
        onNativeKeyUp(KeyEvent.KEYCODE_MEDIA_PAUSE);
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (stale) {
            if (isTaskRoot()) startActivity(new Intent(this, LauncherActivity.class));  // (nothing was under this one)
            finish();
        }
        if (mBrokenLibraries || isFinishing()) return;
        registerReceiver(unplugged, new IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY), RECEIVER_NOT_EXPORTED);
        AudioManager audio = getSystemService(AudioManager.class);
        audioMode = audio.getMode();
        audio.addOnModeChangedListener(getMainExecutor(), calls);
        getSystemService(DisplayManager.class).registerDisplayListener(screens, null);
        if (mSurface != null) mSurface.getHolder().addCallback(new SurfaceHolder.Callback() {
            // A new one after each time away, SDL's window on it already (its callback was there first). SDL's own events
            // don't say it for sure: a pause and its end within one of the game's frames cancel each other out.
            @Override public void surfaceCreated(SurfaceHolder holder) {
                askPictureRate();
                try {
                    nativeSurface();
                } catch (UnsatisfiedLinkError e) {
                    android.util.Log.w("captaintoad", "the game isn't told of a new surface: it was built by an older app");
                }
            }
            @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}
            @Override public void surfaceDestroyed(SurfaceHolder holder) {}
        });
        listening = true;
    }

    // Android starts the game itself where the player left it, from the list of recent apps: the app may have been updated
    // since, or the game removed. The library of before then met another version's Java, or wasn't there. The app's first
    // screen, under this one, says what to do.
    private boolean stale;

    @Override public void loadLibraries() {
        if (!DeviceBuild.ready(this)) {
            stale = true;
            throw new UnsatisfiedLinkError("The game has to be built first.");
        }
        System.load(getMainSharedObject());
        nativeSetenv("XDG_DATA_HOME", getFilesDir().getAbsolutePath());
    }

    @Override protected String getMainSharedObject() {
        return DeviceBuild.library(this).getAbsolutePath();
    }

    @Override protected String[] getArguments() {
        return new String[] { "--game", DeviceBuild.gameDirectory(this).toString() };
    }

    // Played while another window has the focus (Focus): a touch, a press, or a stick or the cross pad pushed well over (a
    // resting stick's drift isn't play).
    @Override public boolean dispatchTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) playedHere();
        return super.dispatchTouchEvent(event);
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (event.getAction() == KeyEvent.ACTION_DOWN) playedHere();
        return super.dispatchKeyEvent(event);
    }

    private static final int[] STICK_AXES = { MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_HAT_X, MotionEvent.AXIS_HAT_Y };

    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (event.getActionMasked() == MotionEvent.ACTION_MOVE && (event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
            for (int axis : STICK_AXES)
                if (Math.abs(event.getAxisValue(axis)) > 0.5f) { playedHere(); break; }
        return super.dispatchGenericMotionEvent(event);
    }

    private static native void nativeSurface();  // the window has another surface to draw on
    private final Focus focus = new Focus();
    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        focus.system(hasFocus);
    }
    private void playedHere() {
        if (!resumed || !focus.input()) return;
        android.util.Log.i("captaintoad", "played while another window has the focus: the game goes on");
        nativeFocusChanged(true);
    }

    private boolean resumed;

    @Override protected void onResume() {
        super.onResume();
        resumed = !stale && !mBrokenLibraries;
    }

    @Override protected void onPause() {
        resumed = false;
        super.onPause();
    }

    @Override protected void onDestroy() {
        if (listening) {
            unregisterReceiver(unplugged);
            getSystemService(DisplayManager.class).unregisterDisplayListener(screens);
            getSystemService(AudioManager.class).removeOnModeChangedListener(calls);
        }
        // SDL gives the game a second to end, and then its process is ended below: a save being written and the graphics
        // cache can take some four. (The game ends the process itself once they are written.)
        Thread game = mSDLThread;
        if (game != null && game.isAlive()) {
            nativeSendQuit();
            try {
                game.join(5000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        super.onDestroy();
        if (isFinishing()) android.os.Process.killProcess(android.os.Process.myPid());
    }
}
