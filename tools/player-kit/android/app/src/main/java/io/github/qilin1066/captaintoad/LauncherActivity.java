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
    private static final int IMPORT = 1, EXPORT_LOG = 2, BACK_UP_SAVES = 3, RESTORE_SAVES = 4, NOTIFY = 5, ADD_MOD = 6, ADD_ZIP = 7;
    private Button play, choose, log, backUp, restore, stop, room, mods, pictures;
    // Process-wide, not the activity's: a copy or build thread outlives an activity the system recreates (a language
    // or font size change), and the new one must neither offer "Build game" again nor be told about the old one's
    // dialogs. The threads report to whichever activity is showing now (current).
    private static volatile boolean copying, building;
    private static volatile String lastStatus;
    private static Thread worker;                // the game's copy or build, for Stop; main thread only
    private static volatile boolean stopping;
    private static String[] untold;              // what a work's failure would have been told as, had the app been open; main thread only
    private static final android.os.Handler MAIN = new android.os.Handler(android.os.Looper.getMainLooper());
    private boolean shown, resumed;
    private static java.lang.ref.WeakReference<LauncherActivity> current = new java.lang.ref.WeakReference<>(null);
    private TextView status;
    private android.widget.ProgressBar bar;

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
        onUi(a -> { if (!stopping && lastStatus != null) a.showWork(value); });
    }

    private void showWork(String value) {
        status.setText(Say.in(value));
        int part = ToolOutput.part(value);
        bar.setIndeterminate(part < 0);
        if (part >= 0) bar.setProgress(part);
    }
    // The Stop button's, and that of the notification. Main thread.
    static void stopWork() {
        if (worker == null || stopping) return;
        stopping = true;
        lastStatus = "Stopping…";
        WorkService.say(lastStatus);
        worker.interrupt();
        onUi(a -> {
            a.stop.setEnabled(false);
            a.showWork("Stopping…");
        });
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
        showWork(what);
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
            else if (failed != null) untold = new String[] { title, text };  // (the notification may be refused, or wiped away)
        });
    }
    // The picker opens at the folder of a copy that was cut off.
    private Intent chooseGame() {
        Intent choice = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        String from = DeviceBuild.copyBegun(this, importDestination(this));
        if (from != null) choice.putExtra(DocumentsContract.EXTRA_INITIAL_URI,
            DocumentsContract.buildDocumentUriUsingTree(Uri.parse(from), DocumentsContract.getTreeDocumentId(Uri.parse(from))));
        return choice;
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

    // The game was copied to the shared storage, and Android hasn't got that at the moment (it is being checked, or its
    // service has stopped): "Choose your game folder" would copy it a second time, to another place.
    private static boolean storageAway(Context context) {
        return context.getExternalFilesDir(null) == null && !new File(context.getFilesDir(), "disc").exists() && DeviceBuild.any(context);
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
        float density = getResources().getDisplayMetrics().density;
        int pad = Math.round(20 * density), gap = Math.round(6 * density), widest = Math.round(640 * density);
        // On a tablet or in landscape the lines and buttons went from edge to edge of the screen.
        LinearLayout view = new LinearLayout(this) {
            @Override protected void onMeasure(int width, int height) {
                super.onMeasure(MeasureSpec.makeMeasureSpec(Math.min(MeasureSpec.getSize(width), widest), MeasureSpec.EXACTLY), height);
            }
        };
        view.setOrientation(LinearLayout.VERTICAL);
        view.setPadding(pad, pad, pad, pad);
        TextView name = new TextView(this);
        name.setText(title()); name.setTextSize(28);
        name.setTypeface(null, android.graphics.Typeface.BOLD); name.setAccessibilityHeading(true); view.addView(name);
        TextView notice = new TextView(this);
        notice.setText(Say.in("Experimental Android build\nAndroid 13+ · ARM64 · Vulkan 1.3"));
        notice.setTextSize(14); notice.setPadding(0, gap / 2, 0, pad); view.addView(notice);
        status = new TextView(this); status.setTextSize(18);
        status.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(status);
        bar = new android.widget.ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(100); view.addView(bar, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        TextView instruction = new TextView(this);
        instruction.setText(Say.in("Choose your own extracted Nintendo Switch copy with the 1.3.0 update. "
            + "The folder must contain exefs/main, exefs/sdk and romfs."));
        instruction.setPadding(0, gap, 0, gap); view.addView(instruction);
        choose = new Button(this); choose.setAllCaps(false); view.addView(choose);
        choose.setOnClickListener(v -> { if (gameOff("choose another folder")) pick(chooseGame(), IMPORT); });
        play = new Button(this); play.setText(Say.in("Play")); play.setAllCaps(false); view.addView(play);
        play.setOnClickListener(v -> {
            if (DeviceBuild.ready(this)) playGame(0);
            else askThenBuild();
        });
        stop = new Button(this); stop.setText(Say.in("Stop")); stop.setAllCaps(false); view.addView(stop);
        stop.setOnClickListener(v -> stopWork());
        Button help = new Button(this);
        help.setText(Say.in("Setup help")); help.setAllCaps(false);
        view.addView(help);
        help.setOnClickListener(v -> message("Playing Captain Toad: Treasure Tracker",
            "Prepare your game folder as described in the project's README. "
            + "Allow 8 GB free for the build. Play with a controller, or with the sticks and buttons on the screen: "
            + "their button at the top, or Back, opens the settings."));
        backUp = new Button(this); backUp.setText(Say.in("Back up saves")); backUp.setAllCaps(false); view.addView(backUp);
        backUp.setOnClickListener(v -> {
            boolean none;
            try {
                none = SaveArchive.saves(dataFolder()).isEmpty();
            } catch (IOException e) {
                none = false;  // (the backup itself says what is wrong)
            }
            if (none) {
                message("No saves yet", "Play until the game has saved, then try again.");
                return;
            }
            pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("application/zip")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, "captaintoad-saves-"
                    + new java.text.SimpleDateFormat("yyyy-MM-dd", java.util.Locale.ROOT).format(new java.util.Date()) + ".zip"), BACK_UP_SAVES);
        });
        restore = new Button(this); restore.setText(Say.in("Restore saves")); restore.setAllCaps(false); view.addView(restore);
        restore.setOnClickListener(v -> { if (gameOff("restore your saves")) new AlertDialog.Builder(this).setTitle(Say.in("Restore saves"))
            .setMessage(Say.in("Choose a saves file made with Back up saves. Its save and settings take the place of the ones here. "
                + "The game keeps a copy of the save it replaces."))
            .setNegativeButton(Say.in("Cancel"), null)
            .setPositiveButton(Say.in("Choose file"), (d, w) -> pick(new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*")
                .addCategory(Intent.CATEGORY_OPENABLE), RESTORE_SAVES)).show(); });
        log = new Button(this); log.setText(Say.in("Save troubleshooting log")); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> {
            if (logFiles().isEmpty()) { message("No log yet", "Start the game first."); return; }
            pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, "captaintoad.log"), EXPORT_LOG);
        });
        mods = new Button(this); mods.setText(Say.in("Mods")); mods.setAllCaps(false); view.addView(mods);
        mods.setOnClickListener(v -> showMods());
        pictures = new Button(this); pictures.setText(Say.in("Screenshots to the gallery")); pictures.setAllCaps(false); view.addView(pictures);
        pictures.setOnClickListener(v -> copyScreenshots());
        room = new Button(this); room.setText(Say.in("Free up space")); room.setAllCaps(false); view.addView(room);
        room.setOnClickListener(v -> { if (gameOff("free up space")) freeSpace(); });
        android.widget.ScrollView scroll = new android.widget.ScrollView(this);
        scroll.addView(view, new android.widget.FrameLayout.LayoutParams(android.widget.FrameLayout.LayoutParams.MATCH_PARENT,
            android.widget.FrameLayout.LayoutParams.WRAP_CONTENT, android.view.Gravity.CENTER_HORIZONTAL));
        setContentView(scroll);
        // Android 15 draws apps under the status bar, the navigation bar and a camera's cut-out.
        scroll.setOnApplyWindowInsetsListener((v, insets) -> {
            android.graphics.Insets bars = insets.getInsets(
                android.view.WindowInsets.Type.systemBars() | android.view.WindowInsets.Type.displayCutout());
            v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return android.view.WindowInsets.CONSUMED;
        });
        boolean night = (getResources().getConfiguration().uiMode & android.content.res.Configuration.UI_MODE_NIGHT_MASK)
            == android.content.res.Configuration.UI_MODE_NIGHT_YES;
        if (android.os.Build.VERSION.SDK_INT >= 35 && !night) {  // the bars' own icons, white on the light screen
            int dark = android.view.WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                | android.view.WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            getWindow().getInsetsController().setSystemBarsAppearance(dark, dark);
        }
        update();
        if ((copying || building) && lastStatus != null) showWork(lastStatus);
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
        // Android ends the service after its hours, or never let it start; with the app in front it may start again.
        if (worker != null) WorkService.again(getApplicationContext());
        if (untold != null) {
            message(untold[0], untold[1]);
            untold = null;
        }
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
        if (!text.isEmpty() && DeviceBuild.lackedCode(this)) text = GameExit.LACKED_CODE;
        if (!text.isEmpty() && System.currentTimeMillis() - run.getTimestamp() < 10 * 60 * 1000) message("The game stopped", text);
    }
    // A game just left still writes its save, and its process then ends with everything in it, a game started meanwhile
    // too: Play did nothing. So it is waited for, 8 seconds at most (GameActivity.onDestroy ends it in 6).
    private void playGame(int looks) {
        if (looks > 0 && !resumed) return;  // (the player went elsewhere; onResume brings the button back)
        play.setEnabled(false);             // (two quick taps started two, of which the second ended both)
        if (looks < 80 && gameRunning()) {
            status.setText(Say.in("The last game is still ending…"));
            play.postDelayed(() -> playGame(looks + 1), 100);
            return;
        }
        startActivity(new Intent(this, GameActivity.class));
    }
    private boolean gameRunning() {
        java.util.List<android.app.ActivityManager.RunningAppProcessInfo> all =
            getSystemService(android.app.ActivityManager.class).getRunningAppProcesses();
        return all != null && all.stream().anyMatch(p -> p.processName.endsWith(":game"));
    }
    // The game writes its save and settings as it ends: put back under it, they would be lost again.
    private boolean gameOff(String then) {
        if (!gameRunning()) return true;
        message("The game is running", "Leave the game first, then " + then + ".");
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
    // The build's log, the game's and that of the game before it (a player who starts the game again before saving the log
    // has the crash in that one), the oldest first.
    private java.util.List<File> logFiles() {
        String game = getString(R.string.qilin_game);
        File folder = new File(getFilesDir(), "qilin/" + game);
        if (!building) DeviceBuild.completeLog(this);
        java.util.List<File> logs = new java.util.ArrayList<>(java.util.List.of(DeviceBuild.log(this),
            new File(folder, game + ".log.prev"), new File(folder, game + ".log")));
        logs.removeIf(file -> !file.isFile() || file.length() == 0);
        logs.sort(java.util.Comparator.comparingLong(File::lastModified));
        return logs;
    }
    private void update() {
        keepAwake();
        choose.setEnabled(!copying && !building);
        log.setEnabled(!copying && !building);
        backUp.setEnabled(!copying && !building);
        restore.setEnabled(!copying && !building);
        room.setEnabled(!copying && !building);
        mods.setEnabled(!copying && !building);
        pictures.setEnabled(!copying && !building);
        stop.setVisibility(worker != null ? android.view.View.VISIBLE : android.view.View.GONE);
        stop.setEnabled(!stopping);
        bar.setVisibility(copying || building ? android.view.View.VISIBLE : android.view.View.GONE);
        if (copying || building) { play.setEnabled(false); return; }
        if (storageAway(this)) {
            status.setText(Say.in("The device's storage isn't available right now, and the game is on it. If this stays so, restart the device."));
            choose.setEnabled(false);
            room.setEnabled(false);
            play.setEnabled(false);
            return;
        }
        int vulkan = vulkanVersion();
        boolean supported = VulkanSupport.enough(vulkan);
        boolean imported = complete(gameFolder(this));
        boolean ready = imported && DeviceBuild.ready(this);
        boolean begun = DeviceBuild.begun(this);
        status.setText(Say.in(!supported ? VulkanSupport.status(vulkan)
            : !ready && DeviceBuild.copyBegun(this, importDestination(this)) != null ? "Part of the game is copied: choose the same folder again to go on"
            : ready ? "Ready to play" : imported && begun ? "Part of the game is built: the next build goes on from there"
            : imported && DeviceBuild.updated(this) ? "The app was updated: build the game again to play. Saves and settings stay"
            : imported ? DeviceBuild.lastMinutes(this) > 0 ? "Ready to build on this device. The last full build took about "
                + DeviceBuild.lastMinutes(this) + " min" : "Ready to build on this device" : "Choose your extracted game folder to get started"));
        choose.setText(Say.in(imported ? "Change game folder" : "Choose game folder"));
        play.setText(Say.in(ready ? "Play" : begun ? "Go on building" : "Build game"));
        play.setEnabled(supported && imported);
    }
    private static String megabytes(long bytes) { return (bytes >> 20) + " MB"; }
    // Until now only removing the app gave the gigabytes back, and the saves went with it.
    private void freeSpace() {
        copying = true;
        update();
        showStatus("Measuring…");
        Context app = getApplicationContext();
        File original = importDestination(app);
        new Thread(() -> {
            long all = DeviceBuild.size(app, original, true), spare = DeviceBuild.size(app, original, false);
            copying = false;
            lastStatus = null;
            onUi(a -> {
                a.update();
                if (all >> 20 == 0) { a.message("Free up space", "The game takes no space to speak of."); return; }
                AlertDialog.Builder ask = new AlertDialog.Builder(a).setTitle(Say.in("Free up space"))
                    .setNeutralButton(Say.in("Cancel"), null)
                    .setNegativeButton(Say.in("Remove the game"), (d, w) -> a.remove(original, true));
                String text = Say.in("The game takes " + megabytes(all) + ". Removing it keeps your saves and settings; to play again, choose its folder and build it again.");
                if (DeviceBuild.ready(a) && spare >> 20 > 0) {
                    text += "\n\n" + Say.in(megabytes(spare) + " of it only make the next app update quicker to build. The game plays without them.");
                    ask.setPositiveButton(Say.in("Remove those"), (d, w) -> a.remove(original, false));
                }
                ask.setMessage(text).show();
            });
        }, "measure").start();
    }
    private void remove(File original, boolean all) {
        if (copying || building) return;
        copying = true;
        update();
        showStatus("Removing…");
        Context app = getApplicationContext();
        new Thread(() -> {
            String failure = null;
            try {
                DeviceBuild.remove(app, original, all);
            } catch (Exception e) {
                failure = Room.explain(e);
            }
            String said = failure;
            copying = false;
            lastStatus = null;
            onUi(a -> {
                a.update();
                if (said != null) a.message("Could not remove all of it", said);
            });
        }, "remove").start();
    }
    // The game's mods folder is the app's own, out of reach of a file manager: mods come and go here.
    private void showMods() {
        java.util.List<String> names = GameFiles.mods(dataFolder());
        AlertDialog.Builder ask = new AlertDialog.Builder(this).setTitle(Say.in("Mods")).setNegativeButton(Say.in("Cancel"), null)
            .setPositiveButton(Say.in("Add a mod"), (d, w) -> {
                if (gameOff("change the mods")) pick(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), ADD_MOD);
            })
            // (Not only application/zip: some apps give a zip as a file of no known kind.)
            .setNeutralButton(Say.in("Add a zip file"), (d, w) -> {
                if (gameOff("change the mods")) pick(new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*")
                    .addCategory(Intent.CATEGORY_OPENABLE), ADD_ZIP);
            });
        // (A dialog shows a list or a text, not both.)
        if (names.isEmpty()) ask.setMessage(Say.in("Choose a mod's folder or its zip file: one that holds romfs. The game's own files stay as they are, "
            + "and the game's settings turn each mod on or off."));
        else ask.setItems(names.toArray(new String[0]), (d, at) -> {
            if (gameOff("change the mods")) new AlertDialog.Builder(this).setTitle(Say.in("Remove " + names.get(at) + "?"))
                .setNegativeButton(Say.in("Cancel"), null)
                .setPositiveButton(Say.in("Remove"), (e, w) -> work("Removing…", null, null, "Could not remove all of it", app ->
                    GameFiles.removeMod(dataFolder(), names.get(at)))).show();
        });
        ask.show();
    }
    private void copyScreenshots() {
        java.util.List<java.nio.file.Path> files = GameFiles.screenshots(dataFolder());
        if (files.isEmpty()) { message("No screenshots yet", "Take one in the game first, with the controller's Share or Capture button."); return; }
        work("Copying the screenshots…", "Screenshots copied", "They are in your gallery, in Captain Toad.", "Could not copy the screenshots",
            app -> copyToGallery(app, files));
    }
    // Those the gallery has already are left alone.
    private static void copyToGallery(Context app, java.util.List<java.nio.file.Path> files) throws IOException {
        android.content.ContentResolver to = app.getContentResolver();
        Uri images = android.provider.MediaStore.Images.Media.getContentUri(android.provider.MediaStore.VOLUME_EXTERNAL_PRIMARY);
        String name = android.provider.MediaStore.MediaColumns.DISPLAY_NAME, place = android.provider.MediaStore.MediaColumns.RELATIVE_PATH,
            pending = android.provider.MediaStore.MediaColumns.IS_PENDING, folder = "Pictures/Captain Toad/";
        java.util.Set<String> there = new java.util.HashSet<>();
        try (android.database.Cursor cursor = to.query(images, new String[] { name }, place + "=?", new String[] { folder }, null)) {
            while (cursor != null && cursor.moveToNext()) there.add(cursor.getString(0));
        }
        for (java.nio.file.Path file : files) {
            if (there.contains(file.getFileName().toString())) continue;
            android.content.ContentValues about = new android.content.ContentValues();
            about.put(name, file.getFileName().toString());
            about.put(android.provider.MediaStore.MediaColumns.MIME_TYPE, "image/png");
            about.put(place, folder);
            about.put(pending, 1);
            Uri made = to.insert(images, about);
            if (made == null) throw new IOException("The gallery takes no pictures.");
            try {
                try (OutputStream out = to.openOutputStream(made)) {
                    if (out == null) throw new IOException("The gallery takes no pictures.");
                    java.nio.file.Files.copy(file, out);
                }
                about.clear();
                about.put(pending, 0);
                to.update(made, about, null, null);
            } catch (IOException | RuntimeException e) {
                to.delete(made, null, null);  // (no half picture stays)
                throw e;
            }
        }
    }
    private static void addMod(Context app, Uri tree, java.nio.file.Path data) throws IOException {
        android.content.ContentResolver files = app.getContentResolver();
        String folder = DocumentsContract.getTreeDocumentId(tree), called = null;
        java.util.Map<String, String> romfs = new java.util.LinkedHashMap<>();  // the documents of its romfs folders, and their places in the mod
        GameFiles.Parts mod = new GameFiles.Parts();
        // The romfs folder may lie deeper in, as downloads for the console pack it (atmosphere/contents/<id>/romfs).
        // The mod is called after the last folder on the way there that has a name of its own.
        java.util.List<String> level = java.util.List.of(folder);
        String chosen = DocumentTree.name(files, tree, folder);
        java.util.Map<String, String> names = new java.util.HashMap<>(java.util.Map.of(folder, GameFiles.modName(chosen, "")));
        java.util.Map<String, String> paths = new java.util.HashMap<>(java.util.Map.of(folder, chosen + "/"));
        boolean last = "romfs".equalsIgnoreCase(chosen);
        if (last) romfs.put(folder, "romfs");  // (the folder in the mod chosen instead of the mod)
        // (One level more than the first romfs: an add-on's may lie in a folder beside it.)
        for (int depth = 0; depth < 5 && !last && level.size() <= 64; depth++) {
            last = !romfs.isEmpty();
            java.util.List<String> next = new java.util.ArrayList<>();
            for (String in : level)
                for (DocumentTree.Entry entry : DocumentTree.children(files, tree, in, true))
                    if (entry.folder) {
                        if (entry.name.equalsIgnoreCase("romfs")) {
                            if (mod.none()) called = names.get(in);
                            String place = mod.place(paths.get(in));
                            if (place != null) romfs.put(entry.id, place);
                            continue;
                        }
                        paths.put(entry.id, paths.get(in) + entry.name + "/");
                        names.put(entry.id, GameFiles.modName(entry.name, names.get(in)));
                        next.add(entry.id);
                    }
            level = next;
        }
        if (romfs.isEmpty()) throw new IOException("This folder holds no mod: there must be a romfs folder in it.");
        long size = 0;
        for (String one : romfs.keySet()) size += DocumentTree.size(files, tree, one, true);
        DeviceBuild.needRoom(app, data.toFile(), size, "the copy of the mod");
        java.nio.file.Path staged = GameFiles.stageMod(data);
        try {
            for (java.util.Map.Entry<String, String> one : romfs.entrySet()) {
                java.nio.file.Path target = staged.resolve(one.getValue());
                java.nio.file.Files.createDirectories(target.getParent());
                DocumentTree.copy(files, tree, one.getKey(), target.toFile(), 0, true, 64L << 20, total -> {});
            }
            GameFiles.putMod(data, staged, called == null || called.isEmpty() ? GameFiles.freeName(data) : called);
        } finally {
            GameFiles.clear(staged);
        }
    }

    private static void addZip(Context app, Uri zip, java.nio.file.Path data) throws IOException {
        android.content.ContentResolver files = app.getContentResolver();
        String name = null;
        long size = 0;
        try (android.database.Cursor cursor = files.query(zip, null, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int at = cursor.getColumnIndex(android.provider.OpenableColumns.DISPLAY_NAME), sizeAt = cursor.getColumnIndex(android.provider.OpenableColumns.SIZE);
                if (at >= 0) name = cursor.getString(at);
                if (sizeAt >= 0) size = cursor.getLong(sizeAt);
            }
        }
        DeviceBuild.needRoom(app, data.toFile(), size, "the copy of the mod");
        java.nio.file.Path staged = GameFiles.stageMod(data);
        try (InputStream in = files.openInputStream(zip)) {
            if (in == null) throw new IOException("Cannot open " + name + ".");
            String called = GameFiles.unzipMod(new java.io.BufferedInputStream(in, 1 << 16), staged, name);
            GameFiles.putMod(data, staged, called.isEmpty() ? GameFiles.freeName(data) : called);
        } finally {
            GameFiles.clear(staged);
        }
    }

    private interface Job { void run(Context app) throws Exception; }
    // Short work with the app's files, off the UI thread. `done` null: nothing is said when it went well.
    private void work(String what, String done, String text, String failure, Job job) {
        if (copying || building) return;
        copying = true;
        stopping = false;
        update();
        showStatus(what);
        Context app = getApplicationContext();
        new Thread(() -> {
            Exception failed = null;
            try {
                job.run(app);
            } catch (Exception e) {
                failed = e;
            }
            String why = failed == null ? null : Room.explain(failed);
            copying = false;
            lastStatus = null;
            onUi(a -> {
                a.update();
                if (why != null) a.message(failure, why);
                else if (done != null) a.message(done, text);
            });
        }, "files").start();
    }
    // A battery that ends part way ends the build with it.
    private void askThenBuild() {
        android.os.BatteryManager battery = getSystemService(android.os.BatteryManager.class);
        int charge = battery == null ? 0 : battery.getIntProperty(android.os.BatteryManager.BATTERY_PROPERTY_CAPACITY);
        if (charge <= 0 || charge >= 30 || battery.isCharging()) {  // (a device without one says 0 or less)
            buildGame();
            return;
        }
        new AlertDialog.Builder(this).setTitle(Say.in("The battery is at " + charge + "%"))
            .setMessage(Say.in("The build takes a while and uses a lot of power. Connect the charger first, or build now: "
                + "what is compiled is kept if it stops part way."))
            .setNegativeButton(Say.in("Cancel"), null)
            .setPositiveButton(Say.in("Build game"), (d, w) -> buildGame()).show();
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
        new AlertDialog.Builder(this).setTitle(Say.in(title)).setMessage(Say.in(text)).setPositiveButton("OK", null).show();
    }
    // The extracted game's folder copied into `into`: what is in it and the room for it are looked at first, so that a
    // whole Downloads folder chosen by mistake isn't copied before anything is said.
    private static void copyGame(Context app, Uri tree, File into, CopyMarks marks) throws IOException {
        android.content.ContentResolver files = app.getContentResolver();
        DocumentTree.Game game = DocumentTree.game(files, tree);
        if (game.unextracted != null) throw new IOException("This folder holds " + game.unextracted + ", a game file that isn't extracted yet. "
            + "Extract it on a computer as the project's README describes, then choose the extracted folder.");
        if (!game.found()) throw new IOException(WRONG_FOLDER);
        showStatus("Looking through the folder…");
        // Only the game's parts, by the names the build looks for: what else lies in the folder (the files it was
        // extracted from, say) isn't copied.
        long all = 0;
        for (String id : game.parts.values()) all += DocumentTree.size(files, tree, id, true);
        long whole = all, size = all;
        size -= DeviceBuild.size(into.toPath());  // (what a copy that was cut off brought: it is used, or makes room)
        DeviceBuild.needRoom(app, into.getParentFile(), size, "the copy of the game");
        marks.begin();
        long copied = 0;
        for (java.util.Map.Entry<String, String> part : game.parts.entrySet())
            copied = DocumentTree.copy(files, tree, part.getValue(), new File(into, part.getKey()), copied, true, 64L << 20,
                total -> showStatus("Preparing your game… " + (total >> 20) + (whole >= total ? " of " + (whole >> 20) : "") + " MB copied"), marks, part.getKey());
        marks.finish();
        if (!complete(into)) throw new IOException(WRONG_FOLDER);
    }
    private static final String WRONG_FOLDER = "Choose your extracted game folder containing exefs/main, exefs/sdk and romfs.";
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (copying || building) return;
        Uri uri = data.getData();
        if (request == ADD_MOD || request == ADD_ZIP) {
            java.nio.file.Path folder = dataFolder();
            work("Copying the mod…", "The mod is added", "The game uses them the next time it starts.", "Could not add the mod",
                app -> {
                    try {
                        if (request == ADD_ZIP) addZip(app, uri, folder); else addMod(app, uri, folder);
                    } catch (IOException | RuntimeException e) {
                        throw Room.source(e);
                    }
                });
            return;
        }
        copying = true;
        if (request == IMPORT) {
            Context app = getApplicationContext();
            begin("Copying the game…", "disc-copy", () -> {
                Exception failed = null;
                try {
                    DeviceBuild.importImage(app, importDestination(app), uri.toString(), (temporary, marks) -> {
                        try {
                            copyGame(app, uri, temporary, marks);
                        } catch (IOException | RuntimeException e) {
                            throw Room.source(e);
                        }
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
        java.util.List<File> logs = logFiles();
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
                    // ("wt": over a longer file, its end stayed behind the log.)
                    try (OutputStream out = app.getContentResolver().openOutputStream(uri, "wt")) {
                        if (out == null) throw new IOException("Cannot write the log.");
                        out.write(DeviceBuild.about(app).getBytes(java.nio.charset.StandardCharsets.UTF_8));
                        byte[] buffer = new byte[65536]; int n;
                        for (File file : logs) {
                            out.write(("==== " + file.getName() + ", " + new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm",
                                java.util.Locale.ROOT).format(new java.util.Date(file.lastModified())) + "\n")
                                .getBytes(java.nio.charset.StandardCharsets.UTF_8));
                            try (InputStream in = new FileInputStream(file)) {
                                while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
                            }
                            out.write('\n');
                        }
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
