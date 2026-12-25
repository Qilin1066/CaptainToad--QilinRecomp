package io.github.qilin1066.captaintoad;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

// Import the player's extracted game before building on the device.
public final class LauncherActivity extends Activity {
    private static final int IMPORT = 1, EXPORT_LOG = 2, BACK_UP_SAVES = 3, RESTORE_SAVES = 4, NOTIFY = 5;
    private Button play, choose, log, backUp, restore, stop;
    // Process-wide, not the activity's: a copy or build thread outlives an activity the system recreates (a language
    // or font size change), and the new one must neither offer "Build game" again nor be told about the old one's
    // dialogs. The threads report to whichever activity is showing now (current).
    private static volatile boolean copying, building;
    private static volatile String lastStatus;
    private static Thread worker;                // the game's copy or build, for Stop; main thread only
    private static volatile boolean stopping;
    private static final android.os.Handler MAIN = new android.os.Handler(android.os.Looper.getMainLooper());
    private boolean shown, resumed;
    private static java.lang.ref.WeakReference<LauncherActivity> current = new java.lang.ref.WeakReference<>(null);
    private TextView status;

    // Runs `action` on the UI thread of the activity showing now, if any (none: the work's result is seen at the
    // next start through update()).
    private static void onUi(java.util.function.Consumer<LauncherActivity> action) {
        LauncherActivity a = current.get();
        if (a == null) return;
        a.runOnUiThread(() -> {
            LauncherActivity now = current.get();
            if (now != null && !now.isFinishing() && !now.isDestroyed()) action.accept(now);
        });
    }
    private static void showStatus(String value) {
        if (stopping) return;
        lastStatus = value;
        MAIN.post(() -> { if (!stopping && lastStatus != null) WorkService.say(value); });
        onUi(a -> { if (!stopping && lastStatus != null) a.status.setText(value); });
    }

    // The game's copy or build: it goes on while the player is in another app (WorkService), and can be stopped.
    private void begin(String what, String thread, Runnable job) {
        stopping = false;
        lastStatus = what;
        WorkService.begin(getApplicationContext(), what);
        if (checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(new String[] { android.Manifest.permission.POST_NOTIFICATIONS }, NOTIFY);
        worker = new Thread(job, thread);
        update();
        status.setText(what);
        worker.start();
    }
    // From its thread. `failed`: null when all went well.
    private static void finished(Context app, String done, String failure, Exception failed) {
        MAIN.post(() -> {
            boolean stopped = stopping && failed != null;
            copying = building = stopping = false;
            worker = null;
            lastStatus = null;
            WorkService.end();
            LauncherActivity a = current.get();
            boolean there = a != null && !a.isFinishing() && !a.isDestroyed();
            if (there) a.update();
            if (stopped) return;
            String title = failed == null ? app.getString(R.string.app_name) : failure, text = failed == null ? done : Room.explain(failed);
            if (!there || !a.shown) WorkService.done(app, title, text);
            if (there && failed != null) a.message(title, text);
        });
    }
    private void pick(Intent intent, int request) {
        try {
            startActivityForResult(intent, request);
        } catch (android.content.ActivityNotFoundException e) {
            message("No file picker", "This device has no app to choose folders or files with (the system's Files app).");
        }
    }
    // The screen stays on while a build or copy runs: with it off, Android may stop the app part way.
    private void keepAwake() {
        if (copying || building) getWindow().addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }
    @Override protected void onDestroy() {
        if (current.get() == this) current = new java.lang.ref.WeakReference<>(null);
        super.onDestroy();
    }
    static File gameFolder(Context context) {
        return DeviceBuild.importedImage(context, importDestination(context));
    }
    private static File importDestination(Context context) {
        File directory = context.getExternalFilesDir(null);
        return new File(directory != null ? directory : context.getFilesDir(), "disc");
    }

    private static boolean complete(File folder) {
        return new File(folder, "exefs/main").isFile() && new File(folder, "exefs/sdk").isFile()
            && new File(folder, "romfs").isDirectory();
    }
    private int vulkanVersion() {
        for (FeatureInfo f : getPackageManager().getSystemAvailableFeatures())
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(f.name)) return f.version;
        return 0;
    }
    private String title() { return getString(R.string.app_name); }
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        current = new java.lang.ref.WeakReference<>(this);
        LinearLayout view = new LinearLayout(this);
        view.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * getResources().getDisplayMetrics().density);
        view.setPadding(pad, pad, pad, pad);
        TextView name = new TextView(this);
        name.setText(title()); name.setTextSize(28);
        name.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(name);
        TextView notice = new TextView(this);
        notice.setText("Experimental Android build\nAndroid 13+ · ARM64 · Vulkan 1.3");
        notice.setTextSize(14); notice.setPadding(0, 8, 0, pad); view.addView(notice);
        status = new TextView(this); status.setTextSize(18);
        status.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(status);
        TextView instruction = new TextView(this);
        instruction.setText("Choose your own extracted Nintendo Switch copy with the 1.3.0 update. "
            + "The folder must contain exefs/main, exefs/sdk and romfs.");
        instruction.setPadding(0, 8, 0, 12); view.addView(instruction);
        choose = new Button(this); choose.setAllCaps(false); view.addView(choose);
        choose.setOnClickListener(v -> pick(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), IMPORT));
        play = new Button(this); play.setText("Play"); play.setAllCaps(false); view.addView(play);
        play.setOnClickListener(v -> {
            if (DeviceBuild.ready(this)) startActivity(new Intent(this, GameActivity.class));
            else buildGame();
        });
        stop = new Button(this); stop.setText("Stop"); stop.setAllCaps(false); view.addView(stop);
        stop.setOnClickListener(v -> {
            if (worker == null) return;
            stopping = true;
            lastStatus = "Stopping…";
            stop.setEnabled(false);
            status.setText(lastStatus);
            worker.interrupt();
        });
        Button help = new Button(this);
        help.setText("Setup help");
        view.addView(help);
        help.setOnClickListener(v -> message("Playing Captain Toad: Treasure Tracker",
            "Prepare your game folder as described in the project's README. "
            + "Allow 12 GB free for the build and connect a controller to play."));
        backUp = new Button(this); backUp.setText("Back up saves"); backUp.setAllCaps(false); view.addView(backUp);
        backUp.setOnClickListener(v -> {
            if (!dataFolder().resolve("save/" + SaveArchive.SAVE).toFile().isFile()) {
                message("No saves yet", "Play until the game has saved, then try again.");
                return;
            }
            pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("application/zip")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, "captaintoad-saves-"
                    + new java.text.SimpleDateFormat("yyyy-MM-dd", java.util.Locale.ROOT).format(new java.util.Date()) + ".zip"), BACK_UP_SAVES);
        });
        restore = new Button(this); restore.setText("Restore saves"); restore.setAllCaps(false); view.addView(restore);
        restore.setOnClickListener(v -> { if (gameOff()) new AlertDialog.Builder(this).setTitle("Restore saves")
            .setMessage("Choose a saves file made with Back up saves. Its save and settings take the place of the ones here. "
                + "The game keeps a copy of the save it replaces.")
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Choose file", (d, w) -> pick(new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*")
                .addCategory(Intent.CATEGORY_OPENABLE), RESTORE_SAVES)).show(); });
        log = new Button(this); log.setText("Save troubleshooting log"); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> {
            if (!logFile().isFile()) { message("No log yet", "Start the game first."); return; }
            pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, logFile().getName()), EXPORT_LOG);
        });
        android.widget.ScrollView scroll = new android.widget.ScrollView(this);
        scroll.addView(view); setContentView(scroll);
        // Android 15 draws apps under the status bar, the navigation bar and a camera's cut-out.
        scroll.setOnApplyWindowInsetsListener((v, insets) -> {
            android.graphics.Insets bars = insets.getInsets(
                android.view.WindowInsets.Type.systemBars() | android.view.WindowInsets.Type.displayCutout());
            v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return android.view.WindowInsets.CONSUMED;
        });
        if (android.os.Build.VERSION.SDK_INT >= 35) {  // the bars' own icons, white on this light screen
            int dark = android.view.WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                | android.view.WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            getWindow().getInsetsController().setSystemBarsAppearance(dark, dark);
        }
        update();
        if ((copying || building) && lastStatus != null) status.setText(lastStatus);
        // CI's check of the toolchain in an emulator (a debug APK only): see DeviceBuild.selfTest.
        // Once per launch: not again when the activity is recreated (a rotation, say).
        if (BuildConfig.DEBUG && state == null && getIntent().getBooleanExtra("qilin.selftest", false)) selfTest();
    }
    // Back from the game or another app.
    @Override protected void onResume() {
        super.onResume();
        resumed = true;
        if (!copying && !building) update();
        status.postDelayed(this::tellGameExit, 1000);  // (Android notes a process's end a moment after it)
    }
    @Override protected void onPause() {
        resumed = false;
        super.onPause();
    }
    @Override protected void onStart() {
        super.onStart();
        shown = true;
        WorkService.seen(this);
    }
    @Override protected void onStop() {
        shown = false;
        super.onStop();
    }
    // A game that has just stopped by itself, said once.
    private void tellGameExit() {
        if (!resumed) return;
        java.util.List<android.app.ApplicationExitInfo> runs = GameExit.last(this);
        if (runs.isEmpty()) return;
        android.app.ApplicationExitInfo run = runs.get(0);
        android.content.SharedPreferences told = getSharedPreferences("launcher", MODE_PRIVATE);
        if (run.getTimestamp() <= told.getLong("exit", 0)) return;
        told.edit().putLong("exit", run.getTimestamp()).apply();
        String text = GameExit.text(run.getReason(), run.getStatus(), run.getImportance());
        if (!text.isEmpty() && System.currentTimeMillis() - run.getTimestamp() < 10 * 60 * 1000) message("The game stopped", text);
    }
    // The game writes its save and settings as it ends: put back under it, they would be lost again.
    private boolean gameOff() {
        java.util.List<android.app.ActivityManager.RunningAppProcessInfo> all =
            getSystemService(android.app.ActivityManager.class).getRunningAppProcesses();
        if (all == null || all.stream().noneMatch(p -> p.processName.endsWith(":game"))) return true;
        message("The game is running", "Leave the game first, then restore your saves.");
        return false;
    }
    private void selfTest() {
        building = true; update();
        Context app = getApplicationContext();
        new Thread(() -> {
            String result;
            try {
                DeviceBuild.selfTest(app, LauncherActivity::showStatus);
                result = "SELFTEST OK\n";
            } catch (Exception e) {
                result = "SELFTEST FAILED: " + e + "\n";
            }
            try {
                java.nio.file.Files.write(DeviceBuild.log(app).toPath(), result.getBytes(java.nio.charset.StandardCharsets.UTF_8),
                    java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.APPEND);
            } catch (IOException ignored) {}
            String shown = result.trim();
            building = false;
            lastStatus = null;
            onUi(a -> { a.update(); a.status.setText(shown); });
        }, "self-test").start();
    }
    private java.nio.file.Path dataFolder() {
        return new File(getFilesDir(), "qilin/" + getString(R.string.qilin_game)).toPath();
    }
    // The newer of the build's log and the game's: the build's is there after every build, and taking it whenever it was
    // there meant that the log of a game that then failed could never be saved.
    private File logFile() {
        File buildLog = DeviceBuild.log(this);
        String game = getString(R.string.qilin_game);
        File gameLog = new File(getFilesDir(), "qilin/" + game + "/" + game + ".log");
        if (!gameLog.isFile()) return buildLog;
        if (!buildLog.isFile()) return gameLog;
        return gameLog.lastModified() >= buildLog.lastModified() ? gameLog : buildLog;
    }
    private void update() {
        keepAwake();
        choose.setEnabled(!copying && !building);
        log.setEnabled(!copying && !building);
        backUp.setEnabled(!copying && !building);
        restore.setEnabled(!copying && !building);
        stop.setVisibility(worker != null ? android.view.View.VISIBLE : android.view.View.GONE);
        stop.setEnabled(!stopping);
        if (copying || building) { play.setEnabled(false); return; }
        int vulkan = vulkanVersion();
        boolean supported = VulkanSupport.enough(vulkan);
        boolean imported = complete(gameFolder(this));
        boolean ready = imported && DeviceBuild.ready(this);
        status.setText(!supported ? VulkanSupport.status(vulkan)
            : ready ? "Ready to play" : imported ? "Ready to build on this device" : "Choose your extracted game folder to get started");
        choose.setText(imported ? "Change game folder" : "Choose game folder");
        play.setText(ready ? "Play" : "Build game");
        play.setEnabled(supported && imported);
    }
    private void buildGame() {
        if (building || copying) return;
        building = true;
        Context app = getApplicationContext();
        begin("Preparing the build…", "game-build", () -> {
            Exception failed = null;
            try {
                DeviceBuild.build(app, LauncherActivity::showStatus);
            } catch (Exception e) {
                failed = e;
            }
            finished(app, "The game is built: ready to play.", "Could not build the game", failed);
        });
    }

    private void message(String title, String text) {
        if (isFinishing() || isDestroyed()) return;
        new AlertDialog.Builder(this).setTitle(title).setMessage(text).setPositiveButton("OK", null).show();
    }
    // The extracted game's folder copied into `into`: what is in it and the room for it are looked at first, so that a
    // whole Downloads folder chosen by mistake isn't copied before anything is said.
    private static void copyGame(Context app, Uri tree, File into) throws IOException {
        android.content.ContentResolver files = app.getContentResolver();
        String folder = DocumentsContract.getTreeDocumentId(tree);
        boolean exefs = false, romfs = false;
        for (DocumentTree.Entry entry : DocumentTree.children(files, tree, folder, true)) {
            exefs |= entry.folder && entry.name.equals("exefs");
            romfs |= entry.folder && entry.name.equals("romfs");
        }
        if (!exefs || !romfs) throw new IOException(WRONG_FOLDER);
        showStatus("Looking through the folder…");
        long size = DocumentTree.size(files, tree, folder, true);
        DeviceBuild.needRoom(app, into.getParentFile(), size, "the copy of the game");
        DocumentTree.copy(files, tree, folder, into, 0, true, 64L << 20, total -> showStatus("Preparing your game… "
            + (total >> 20) + (size >= total ? " of " + (size >> 20) : "") + " MB copied"));
        if (!complete(into)) throw new IOException(WRONG_FOLDER);
    }
    private static final String WRONG_FOLDER = "Choose your extracted game folder containing exefs/main, exefs/sdk and romfs.";
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (copying || building) return;
        Uri uri = data.getData();
        copying = true;
        if (request == IMPORT) {
            Context app = getApplicationContext();
            begin("Copying the game…", "disc-copy", () -> {
                Exception failed = null;
                try {
                    DeviceBuild.importImage(app, importDestination(app), "disc.importing", temporary -> {
                        copyGame(app, uri, temporary);
                        DeviceBuild.checkDisc(app, temporary);
                    });
                } catch (Exception e) {
                    failed = e;
                }
                finished(app, "The game is copied: ready to build.", "Could not copy the game", failed);
            });
            return;
        }
        stopping = false;
        update();
        showStatus(request == BACK_UP_SAVES ? "Backing up the saves…"
            : request == RESTORE_SAVES ? "Restoring the saves…" : "Exporting log…");
        Context app = getApplicationContext();
        File logSource = logFile();
        java.nio.file.Path saves = dataFolder();
        new Thread(() -> {
            String done = null;
            try {
                if (request == BACK_UP_SAVES) {
                    // Made whole first: a save that can't be read mustn't empty the file chosen, often the last backup.
                    java.io.ByteArrayOutputStream made = new java.io.ByteArrayOutputStream();
                    SaveArchive.write(saves, made);
                    try (OutputStream out = app.getContentResolver().openOutputStream(uri, "wt")) {
                        if (out == null) throw new IOException("Cannot write the saves file.");
                        made.writeTo(out);
                    }
                    done = "The saves and settings are in the file you chose.";
                } else if (request == RESTORE_SAVES) {
                    try (InputStream in = app.getContentResolver().openInputStream(uri)) {
                        if (in == null) throw new IOException("Cannot read the saves file.");
                        SaveArchive.restore(in, saves);
                    }
                    done = "The game uses them the next time it starts.";
                } else if (request == EXPORT_LOG) {
                    try (InputStream in = new FileInputStream(logSource);
                         OutputStream out = app.getContentResolver().openOutputStream(uri)) {
                        if (out == null) throw new IOException("Cannot write the log.");
                        byte[] buffer = new byte[65536]; int n;
                        while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
                    }
                }
                copying = false;
                lastStatus = null;
                final String outcome = done;
                onUi(a -> {
                    a.update();
                    if (outcome != null) a.message(request == BACK_UP_SAVES ? "Saves backed up" : "Saves restored", outcome);
                });
            } catch (Exception e) {
                copying = false;
                lastStatus = null;
                onUi(a -> { a.update(); a.message(request == EXPORT_LOG ? "Could not save the log"
                    : request == BACK_UP_SAVES ? "Could not back up the saves" : "Could not restore the saves", Room.explain(e)); });
            }
        }, "files").start();
    }
}
