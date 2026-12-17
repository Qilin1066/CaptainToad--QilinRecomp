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
    private static final int IMPORT = 1, EXPORT_LOG = 2;
    private Button play, choose, log;
    private boolean copying, building;
    private TextView status;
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
        choose.setOnClickListener(v -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), IMPORT));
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
        log = new Button(this); log.setText("Save troubleshooting log"); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> {
            if (!logFile().isFile()) { message("No log yet", "Start the game first."); return; }
            startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, logFile().getName()), EXPORT_LOG);
        });
        android.widget.ScrollView scroll = new android.widget.ScrollView(this);
        scroll.addView(view); setContentView(scroll);
        update();
        // CI's check of the toolchain in an emulator (a debug APK only): see DeviceBuild.selfTest.
        // Once per launch: not again when the activity is recreated (a rotation, say).
        if (BuildConfig.DEBUG && state == null && getIntent().getBooleanExtra("qilin.selftest", false)) selfTest();
    }
    private void selfTest() {
        building = true; update();
        new Thread(() -> {
            String result;
            try {
                DeviceBuild.selfTest(this, value -> runOnUiThread(() -> status.setText(value)));
                result = "SELFTEST OK\n";
            } catch (Exception e) {
                result = "SELFTEST FAILED: " + e + "\n";
            }
            try {
                java.nio.file.Files.write(DeviceBuild.log(this).toPath(), result.getBytes(java.nio.charset.StandardCharsets.UTF_8),
                    java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.APPEND);
            } catch (IOException ignored) {}
            String shown = result.trim();
            runOnUiThread(() -> { building = false; update(); status.setText(shown); });
        }, "self-test").start();
    }
    private File logFile() {
        File buildLog = DeviceBuild.log(this);
        if (buildLog.isFile()) return buildLog;
        String game = getString(R.string.qilin_game);
        return new File(getFilesDir(), "qilin/" + game + "/" + game + ".log");
    }
    private void update() {
        choose.setEnabled(!copying && !building);
        log.setEnabled(!copying && !building);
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
        new Thread(() -> {
            try {
                DeviceBuild.build(this, value -> runOnUiThread(() -> status.setText(value)));
                runOnUiThread(() -> { building = false; update(); });
            } catch (Exception e) {
                runOnUiThread(() -> {
                    building = false;
                    update();
                    message("Could not build the game", e.getMessage());
                });
            }
        }, "game-build").start();
    }

    private void message(String title, String text) {
        new AlertDialog.Builder(this).setTitle(title).setMessage(text).setPositiveButton("OK", null).show();
    }
    private long copyTree(Uri tree, String id, File into, long copied) throws IOException {
        return DocumentTree.copy(getContentResolver(), tree, id, into, copied, true, 64L << 20,
            total -> runOnUiThread(() -> status.setText("Preparing your game… " + (total >> 20) + " MB copied")));
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (copying) return;
        Uri uri = data.getData();
        copying = true; update();
        status.setText(request == IMPORT ? "Copying the game…" : "Exporting log…");
        new Thread(() -> {
            try {
                if (request == IMPORT) {
                    DeviceBuild.importImage(this, importDestination(this), "disc.importing", temporary -> {
                        copyTree(uri, DocumentsContract.getTreeDocumentId(uri), temporary, 0);
                        if (!complete(temporary))
                            throw new IOException("Choose your extracted game folder containing exefs/main, exefs/sdk and romfs.");
                        DeviceBuild.checkDisc(this, temporary);
                    });
                } else if (request == EXPORT_LOG) {
                    try (InputStream in = new FileInputStream(logFile());
                         OutputStream out = getContentResolver().openOutputStream(uri)) {
                        if (out == null) throw new IOException("Cannot write the log.");
                        byte[] buffer = new byte[65536]; int n;
                        while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
                    }
                }
                runOnUiThread(() -> { copying = false; update(); });
            } catch (Exception e) {
                runOnUiThread(() -> { copying = false; update(); message("Could not complete the copy", e.toString()); });
            }
        }, "disc-copy").start();
    }
}
