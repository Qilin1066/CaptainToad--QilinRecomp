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
    private static final int IMPORT = 1, EXPORT_LOG = 2, BACK_UP_SAVES = 3, RESTORE_SAVES = 4;
    private Button play, choose, log, backUp, restore;
    // Process-wide, not the activity's: a copy or build thread outlives an activity the system recreates (a language
    // or font size change), and the new one must neither offer "Build game" again nor be told about the old one's
    // dialogs. The threads report to whichever activity is showing now (current).
    private static volatile boolean copying, building;
    private static volatile String lastStatus;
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
        lastStatus = value;
        onUi(a -> a.status.setText(value));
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
    private boolean hasVulkan13() {
        for (FeatureInfo f : getPackageManager().getSystemAvailableFeatures())
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(f.name) && f.version >= 0x00403000) return true;
        return false;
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
        restore.setOnClickListener(v -> new AlertDialog.Builder(this).setTitle("Restore saves")
            .setMessage("Choose a saves file made with Back up saves. Its save and settings take the place of the ones here. "
                + "The game keeps a copy of the save it replaces.")
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Choose file", (d, w) -> pick(new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*")
                .addCategory(Intent.CATEGORY_OPENABLE), RESTORE_SAVES)).show());
        log = new Button(this); log.setText("Save troubleshooting log"); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> {
            if (!logFile().isFile()) { message("No log yet", "Start the game first."); return; }
            pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, logFile().getName()), EXPORT_LOG);
        });
        android.widget.ScrollView scroll = new android.widget.ScrollView(this);
        scroll.addView(view); setContentView(scroll);
        update();
        if ((copying || building) && lastStatus != null) status.setText(lastStatus);
        // CI's check of the toolchain in an emulator (a debug APK only): see DeviceBuild.selfTest.
        // Once per launch: not again when the activity is recreated (a rotation, say).
        if (BuildConfig.DEBUG && state == null && getIntent().getBooleanExtra("qilin.selftest", false)) selfTest();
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
    private File logFile() {
        File buildLog = DeviceBuild.log(this);
        if (buildLog.isFile()) return buildLog;
        String game = getString(R.string.qilin_game);
        return new File(getFilesDir(), "qilin/" + game + "/" + game + ".log");
    }
    private void update() {
        keepAwake();
        choose.setEnabled(!copying && !building);
        log.setEnabled(!copying && !building);
        backUp.setEnabled(!copying && !building);
        restore.setEnabled(!copying && !building);
        if (copying || building) { play.setEnabled(false); return; }
        boolean supported = hasVulkan13();
        boolean imported = complete(gameFolder(this));
        boolean ready = imported && DeviceBuild.ready(this);
        status.setText(!supported ? "This device needs a Vulkan 1.3 driver to play."
            : ready ? "Ready to play" : imported ? "Ready to build on this device" : "Choose your extracted game folder to get started");
        choose.setText(imported ? "Change game folder" : "Choose game folder");
        play.setText(ready ? "Play" : "Build game");
        play.setEnabled(supported && imported);
    }
    private void buildGame() {
        if (building || copying) return;
        building = true;
        update();
        Context app = getApplicationContext();
        new Thread(() -> {
            try {
                DeviceBuild.build(app, LauncherActivity::showStatus);
                building = false;
                lastStatus = null;
                onUi(LauncherActivity::update);
            } catch (Exception e) {
                building = false;
                lastStatus = null;
                onUi(a -> { a.update(); a.message("Could not build the game", e.getMessage()); });
            }
        }, "game-build").start();
    }

    private void message(String title, String text) {
        if (isFinishing() || isDestroyed()) return;
        new AlertDialog.Builder(this).setTitle(title).setMessage(text).setPositiveButton("OK", null).show();
    }
    private static long copyTree(Context app, Uri tree, String id, File into, long copied) throws IOException {
        return DocumentTree.copy(app.getContentResolver(), tree, id, into, copied, true, 64L << 20,
            total -> showStatus("Preparing your game… " + (total >> 20) + " MB copied"));
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (copying) return;
        Uri uri = data.getData();
        copying = true; update();
        showStatus(request == IMPORT ? "Copying the game…" : request == BACK_UP_SAVES ? "Backing up the saves…"
            : request == RESTORE_SAVES ? "Restoring the saves…" : "Exporting log…");
        Context app = getApplicationContext();
        File logSource = logFile();
        java.nio.file.Path saves = dataFolder();
        new Thread(() -> {
            String done = null;
            try {
                if (request == IMPORT) {
                    DeviceBuild.importImage(app, importDestination(app), "disc.importing", temporary -> {
                        copyTree(app, uri, DocumentsContract.getTreeDocumentId(uri), temporary, 0);
                        if (!complete(temporary))
                            throw new IOException("Choose your extracted game folder containing exefs/main, exefs/sdk and romfs.");
                        DeviceBuild.checkDisc(app, temporary);
                    });
                } else if (request == BACK_UP_SAVES) {
                    try (OutputStream out = app.getContentResolver().openOutputStream(uri)) {
                        if (out == null) throw new IOException("Cannot write the saves file.");
                        SaveArchive.write(saves, out);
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
                onUi(a -> { a.update(); a.message("Could not complete the copy", e.toString()); });
            }
        }, "disc-copy").start();
    }
}
