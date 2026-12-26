package io.github.qilin1066.captaintoad;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.IBinder;
import android.os.PowerManager;
import android.util.Log;

// Tells Android that a copy or a build goes on while the player is in another app: without it Android soon slows
// the app or ends it, and its compilers with it. The work itself is LauncherActivity's and goes on whether or not
// Android lets this start. Main thread only.
public final class WorkService extends Service {
    private static final int NOTIFICATION = 1, DONE = 2;
    private static final String CHANNEL = "work", DONE_CHANNEL = "done", STOP = "stop";
    private static final long LONGEST = 6L * 60 * 60 * 1000;  // Android's own limit for this kind of service

    private static WorkService running;
    private static String text;  // null: no work

    private PowerManager.WakeLock awake;

    static void begin(Context app, String what) {
        text = what;
        try {
            app.startForegroundService(new Intent(app, WorkService.class));
        } catch (RuntimeException e) {  // refused in the background, or this kind's hours used up
            Log.w("QilinWork", "Android refused the service", e);
        }
    }

    // Work goes on, but Android had ended the service or refused it.
    static void again(Context app) {
        if (text != null && running == null) begin(app, text);
    }

    static void say(String what) {
        if (text == null) return;
        text = what;
        if (running != null) running.getSystemService(NotificationManager.class).notify(NOTIFICATION, running.notification());
    }

    // (Android ends an app whose service is stopped before it has shown its notification: one still starting
    // finds no work in onStartCommand and stops itself.)
    static void end() {
        text = null;
        if (running != null) running.leave();
    }

    // How the work ended, for a player in another app: the notification of its progress went without a word, after
    // what may be an hour's build. (Android drops it where notifications aren't allowed.)
    static void done(Context app, String title, String what) {
        title = Say.in(title);
        what = Say.in(what);
        NotificationManager notifications = app.getSystemService(NotificationManager.class);
        notifications.createNotificationChannel(new NotificationChannel(DONE_CHANNEL, Say.in("Finished"), NotificationManager.IMPORTANCE_DEFAULT));
        notifications.notify(DONE, new Notification.Builder(app, DONE_CHANNEL)
            .setSmallIcon(android.R.drawable.stat_sys_download_done)
            .setContentTitle(title)
            .setContentText(what)
            .setStyle(new Notification.BigTextStyle().bigText(what))
            .setContentIntent(open(app))
            .setAutoCancel(true)
            .build());
    }
    static void seen(Context app) { app.getSystemService(NotificationManager.class).cancel(DONE); }

    private static PendingIntent open(Context app) {
        Intent open = app.getPackageManager().getLaunchIntentForPackage(app.getPackageName());
        return open == null ? null : PendingIntent.getActivity(app, 0, open, PendingIntent.FLAG_IMMUTABLE);
    }

    private Notification notification() {
        int part = ToolOutput.part(text);
        PendingIntent stop = PendingIntent.getService(this, 1, new Intent(this, WorkService.class).setAction(STOP), PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, CHANNEL)
            .setProgress(100, Math.max(part, 0), part < 0)
            .addAction(new Notification.Action.Builder(null, Say.in("Stop"), stop).build())
            .setSmallIcon(android.R.drawable.stat_sys_download)
            .setContentTitle(getString(R.string.app_name))
            .setContentText(text == null ? "" : Say.in(text))
            .setContentIntent(open(this))
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .build();
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && STOP.equals(intent.getAction())) LauncherActivity.stopWork();
        getSystemService(NotificationManager.class).createNotificationChannel(
            new NotificationChannel(CHANNEL, Say.in("Copying and building"), NotificationManager.IMPORTANCE_LOW));
        try {
            startForeground(NOTIFICATION, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        } catch (RuntimeException e) {
            Log.w("QilinWork", "Android refused the notification", e);
            stopSelf();
            return START_NOT_STICKY;
        }
        running = this;
        if (text == null) {
            leave();
        } else if (awake == null) {
            // The processor stays on with the screen off.
            awake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "qilin:work");
            awake.acquire(LONGEST);
        }
        return START_NOT_STICKY;
    }

    private void leave() {
        running = null;
        if (awake != null && awake.isHeld()) awake.release();
        awake = null;
        stopForeground(STOP_FOREGROUND_REMOVE);
        stopSelf();
    }

    // Android 15's limit for this kind of service is reached: it must stop at once, or the app is ended. The work
    // goes on as it did before there was a service, best with the app open.
    @Override public void onTimeout(int startId, int type) { leave(); }

    @Override public void onDestroy() {
        if (running == this) running = null;
        if (awake != null && awake.isHeld()) awake.release();
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) { return null; }
}
