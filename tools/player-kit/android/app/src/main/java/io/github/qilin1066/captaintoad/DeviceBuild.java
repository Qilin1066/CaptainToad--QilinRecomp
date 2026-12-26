package io.github.qilin1066.captaintoad;

import android.app.ActivityManager;
import android.content.Context;
import android.os.storage.StorageManager;
import android.util.Log;
import java.io.BufferedInputStream;
import java.io.File;
import java.io.IOException;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.channels.OverlappingFileLockException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.FileVisitResult;
import java.nio.file.LinkOption;
import java.nio.file.NoSuchFileException;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Future;
import java.util.concurrent.ExecutorCompletionService;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.function.Consumer;
import java.util.function.IntConsumer;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

final class DeviceBuild {
    // The CPU the app's libraries were installed for: ARM64 on a phone, x86_64 in CI's emulator
    // (the self-test APK). Everything the build compiles and links is for that CPU.
    private static final boolean X86_64 = System.getProperty("os.arch", "").contains("x86_64");
    private static final String TRIPLE = X86_64 ? "x86_64-linux-android" : "aarch64-linux-android";
    private static final String PLATFORM = TRIPLE + "33";

    private DeviceBuild() {}

    static File tool(Context context, String name) {
        return new File(context.getApplicationInfo().nativeLibraryDir, "lib" + name + ".so");
    }

    static boolean installed(Context context) { return context.getPackageName().endsWith(".device"); }

    static File log(Context context) { return new File(context.getFilesDir(), "device-build.log"); }

    private static Path work(Context context) {
        return context.getDir("recompile", Context.MODE_PRIVATE).toPath();
    }

    static Path gameDirectory(Context context) { return work(context).resolve("game"); }
    static File library(Context context) { return work(context).resolve("libmain.so").toFile(); }

    private static String kitId(Context context) {
        File apk = new File(context.getApplicationInfo().sourceDir);
        return apk.getPath() + ":" + apk.length() + ":" + apk.lastModified();
    }

    private static String inputId(Context context) throws IOException {
        String selection = imageSelection(context);
        String apk = kitId(context);
        if (!selection.isEmpty()) apk += ":" + selection;
        File disc = DeviceRecipe.identityFile(context);
        return apk + ":" + disc.length() + ":" + disc.lastModified();
    }

    private static String readText(Path file) throws IOException {
        return new String(Files.readAllBytes(file), StandardCharsets.UTF_8);
    }

    // The build's own marks: whole or not there at all, whenever the phone is switched off.
    private static void writeWhole(Path file, String contents) throws IOException {
        Path part = file.resolveSibling(file.getFileName() + ".part");
        try (FileChannel out = FileChannel.open(part, StandardOpenOption.CREATE, StandardOpenOption.WRITE, StandardOpenOption.TRUNCATE_EXISTING)) {
            java.nio.ByteBuffer bytes = java.nio.ByteBuffer.wrap(contents.getBytes(StandardCharsets.UTF_8));
            while (bytes.hasRemaining()) out.write(bytes);
            out.force(true);
        }
        Files.move(part, file, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
    }

    // On the storage itself, not only in memory: a phone whose battery ends then still has it.
    private static void force(Path file) throws IOException {
        try (FileChannel written = FileChannel.open(file, StandardOpenOption.WRITE)) {
            written.force(true);
        }
    }

    private static void writeText(Path file, String contents) throws IOException {
        Files.write(file, contents.getBytes(StandardCharsets.UTF_8));
    }

    static boolean ready(Context context) {
        if (!installed(context)) return true;
        try {
            File built = library(context);
            return DeviceRecipe.identityFile(context).exists() && built.isFile() && built.length() > 0 &&
                   readText(work(context).resolve("complete")).equals(receipt(inputId(context), built));
        } catch (IOException e) {
            return false;
        }
    }

    // Whether the game was built whole, by another version of the app: said, or a player sees only a game that has to be built once more.
    static boolean updated(Context context) {
        try {
            return installed(context) && library(context).isFile() && !readText(work(context).resolve("complete")).startsWith(kitId(context) + ":");
        } catch (IOException none) {  // (never built whole)
            return false;
        }
    }

    // What `complete` says: what the library was made from, and its size (one cut short is no game to play).
    private static String receipt(String input, File library) { return input + ":" + library.length(); }

    // The minutes the last build took that did all of the work, on this very device; 0 for none yet.
    static int lastMinutes(Context context) {
        try {
            return Integer.parseInt(readText(work(context).resolve(TOOK)));
        } catch (IOException | NumberFormatException none) {
            return 0;
        }
    }
    private static final String TOOK = "minutes.txt";

    // Whether a build was begun and didn't get to its end (stopped, failed, or the app or the phone itself was ended): what
    // it made is kept, and the next one goes on from there.
    static boolean begun(Context context) {
        return installed(context) && Files.exists(work(context).resolve("building"));
    }

    // Whether a game was built here, whole or in part, or copied in part.
    static boolean any(Context context) {
        Path root = work(context);
        return Files.exists(root.resolve("complete")) || Files.exists(root.resolve("building")) || Files.exists(root.resolve("copied"))
            || Files.exists(root.resolve("image-selection"));
    }

    // The same of a copy of the game: the folder it is from, or null.
    static String copyBegun(Context context, File original) {
        try {
            Path root = work(context);
            return CopyMarks.from(root.resolve("copied"), imagePath(original, nextSelection(imageSelection(context))).resolveSibling(STAGED));
        } catch (IOException e) {
            return null;
        }
    }

    // The game stopped at a part of its code that this build lacked: it said so in the game folder and took `complete` away
    // (runtime/src/left_out.hpp), and the next build has all of it (qilin lift).
    static boolean lackedCode(Context context) {
        return Files.exists(gameDirectory(context).resolve(LIFT_FULL)) && !ready(context);
    }
    private static final String LIFT_FULL = "lift-full.txt";

    private static boolean kitComplete(Path kit) {
        return presentFile(kit.resolve("runtime.a")) && presentFile(kit.resolve("builtins.a")) &&
               presentFile(kit.resolve("sysroot/usr/lib").resolve(TRIPLE).resolve("33/crtbegin_so.o")) &&
               Files.isDirectory(kit.resolve("sysroot/usr/include/c++/v1")) &&
               Files.isDirectory(kit.resolve("clang/include")) && Files.isDirectory(kit.resolve("include"));
    }

    private static boolean presentFile(Path path) {
        File file = path.toFile();
        return file.isFile() && file.length() > 0;
    }

    private static void unpack(Context context, Path kit) throws IOException {
        Path marker = kit.resolve("apk-version");
        String version = kitId(context);
        if (presentFile(marker) && readText(marker).equals(version) && kitComplete(kit)) return;
        // An interrupted extraction or an APK update can leave files the new kit no longer supplies.
        clearTree(kit);
        List<Path> written = new ArrayList<>();
        try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(
                context.getAssets().open("device-kit.zip")))) {
            for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                Path output = kit.resolve(entry.getName()).normalize();
                if (!output.startsWith(kit) || output.equals(marker) || output.equals(kit))
                    throw new IOException("Invalid path in the compiler kit");
                if (entry.isDirectory()) Files.createDirectories(output);
                else {
                    Files.createDirectories(output.getParent());
                    Files.copy(zip, output, StandardCopyOption.REPLACE_EXISTING);
                    written.add(output);
                }
            }
        }
        // (The mark below stays until the next app update: headers left empty by a battery that ended just now would fail
        // every build until then.)
        for (Path output : written) force(output);
        if (!kitComplete(kit)) throw new IOException("The compiler kit is incomplete. Reinstall the app.");
        writeWhole(marker, version);
    }

    // What the compiled files depend on besides themselves: the compiler, and every header it may read, by their contents
    // (an app update that brings the same ones keeps the files). Read once for each kit unpacked.
    private static String compilerId(Context context, Path kit) throws IOException {
        Path known = kit.resolve("compiler-id");
        if (presentFile(known)) return readText(known);
        List<String> parts = new ArrayList<>(List.of(ObjectCache.digest(tool(context, "qilin_clang").toPath())));
        for (String folder : List.of("include", "clang/include", "sysroot/usr/include")) {
            List<Path> headers;
            try (Stream<Path> found = Files.walk(kit.resolve(folder))) {
                headers = found.filter(Files::isRegularFile).sorted().collect(Collectors.toList());
            }
            for (Path header : headers) {
                parts.add(kit.relativize(header).toString());
                parts.add(ObjectCache.digest(header));
            }
        }
        String id = ObjectCache.key(parts);
        writeWhole(known, id);
        return id;
    }

    // Each program writes to a file of its own beside the log, which takes it in when the program has ended: several run
    // at once, and one that fails is judged by its own words.
    private static final java.util.concurrent.atomic.AtomicInteger PROGRAMS = new java.util.concurrent.atomic.AtomicInteger();

    private static List<File> outputs(Context context) {
        File[] found = context.getFilesDir().listFiles((folder, name) -> name.startsWith(log(context).getName() + "."));
        List<File> outputs = new ArrayList<>(found == null ? List.of() : List.of(found));
        outputs.sort(Comparator.comparingLong(File::lastModified));
        return outputs;
    }

    // (Plain streams: a stopped build's thread can't use the others any more. What can't be written stays for completeLog.)
    private static synchronized void intoLog(Context context, File output) {
        try (java.io.InputStream said = new java.io.FileInputStream(output);
             java.io.OutputStream log = new java.io.FileOutputStream(log(context), true)) {
            // (Not transferTo: from Java 21 on it takes a channel, which an interrupted thread finds closed.)
            byte[] part = new byte[1 << 16];
            for (int n; (n = said.read(part)) > 0;) log.write(part, 0, n);
        } catch (IOException e) {
            Log.w("QilinBuild", "Cannot complete the log", e);
            return;
        }
        output.delete();
    }

    // What was at work when the app was ended: for the log a player saves then. Not while a build runs.
    static void completeLog(Context context) {
        for (File output : outputs(context)) intoLog(context, output);
    }

    private static void beginLog(Context context, String text) throws IOException {
        for (File output : outputs(context)) Files.deleteIfExists(output.toPath());
        writeText(log(context).toPath(), text);
    }

    private static synchronized void appendLog(Context context, String text) throws IOException {
        Files.write(log(context).toPath(), text.getBytes(StandardCharsets.UTF_8), StandardOpenOption.CREATE, StandardOpenOption.APPEND);
    }

    // The head of the log a player sends: what every report had to be asked for first.
    static String about(Context context) {
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        context.getSystemService(ActivityManager.class).getMemoryInfo(memory);
        int vulkan = 0;
        for (android.content.pm.FeatureInfo f : context.getPackageManager().getSystemAvailableFeatures())
            if (android.content.pm.PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(f.name)) vulkan = f.version;
        return "App " + BuildConfig.VERSION_NAME + " on " + android.os.Build.MANUFACTURER + " " + android.os.Build.MODEL
            + " (" + android.os.Build.SOC_MODEL + ", " + Runtime.getRuntime().availableProcessors() + " cores), Android "
            + android.os.Build.VERSION.RELEASE + " (" + android.os.Build.VERSION.SDK_INT + ")\n"
            + VulkanSupport.name(vulkan) + ", memory " + (memory.totalMem >> 20) + " MB, " + (memory.availMem >> 20) + " MB free, storage "
            + (context.getFilesDir().getUsableSpace() >> 20) + " MB free, " + (ready(context) ? "game built" : "game not built") + "\n\n";
    }

    // Said before the work is begun, not when the device is full. What Android can free from other apps' caches counts, and
    // it is asked to free it.
    static void needRoom(Context context, File folder, long bytes, String what) throws IOException {
        if (bytes <= 0) return;
        long now = folder.getUsableSpace(), free = now;
        StorageManager storage = context.getSystemService(StorageManager.class);
        UUID volume = null;
        try {
            volume = storage.getUuidForPath(folder);
            free = Math.max(free, storage.getAllocatableBytes(volume));
        } catch (IOException | RuntimeException e) {
            Log.w("QilinBuild", "Android doesn't say how much room it can make", e);
        }
        String problem = Room.problem(what, bytes, free);
        if (problem != null) throw new IOException(problem);
        try {
            if (volume != null && now < bytes) storage.allocateBytes(volume, bytes);
        } catch (IOException | RuntimeException e) {
            Log.w("QilinBuild", "Android didn't make room", e);   // (the work itself says if the device fills)
        }
    }

    // What a build can take: less by what an earlier one keeps.
    private static long spaceNeeded(Context context) {
        Path root = work(context);
        return Math.max(Room.BUILD - size(List.of(root.resolve("objects"), root.resolve("generated"), root.resolve("kit"))), 512L << 20);
    }

    // A program Android ended (SIGKILL), for want of memory.
    static final class KilledException extends IOException {
        private static final long serialVersionUID = 1L;
        KilledException(String stage) {
            super(stage + " was stopped by Android: the device ran out of memory. Close other apps, then tap Build game again: "
                + "what is already compiled is kept.");
        }
    }

    // A program that failed, with its own word for why ("" for none).
    static final class ToolException extends IOException {
        private static final long serialVersionUID = 1L;
        final String reason;
        ToolException(String message, String reason) {
            super(message);
            this.reason = reason;
        }
    }

    // The programs this app has started and theirs, by /proc (an app sees its own processes there). qilin runs the lifter's
    // Python, which has workers of its own: ending qilin alone would leave them at work in a folder being cleared.
    private static List<Integer> descendants() {
        List<int[]> all = new ArrayList<>();
        File[] processes = new File("/proc").listFiles((folder, name) -> name.matches("[0-9]+"));
        if (processes == null) return new ArrayList<>();
        for (File process : processes) {
            try {
                String stat = readText(process.toPath().resolve("stat"));
                // pid (name) state parent ...: the name may hold anything, so from its last bracket.
                String[] rest = stat.substring(stat.lastIndexOf(')') + 2).split(" ");
                all.add(new int[] { Integer.parseInt(process.getName()), Integer.parseInt(rest[1]) });
            } catch (IOException | RuntimeException gone) {
                // (ended since, or not ours)
            }
        }
        List<Integer> found = new ArrayList<>(List.of(android.os.Process.myPid()));
        for (int i = 0; i < found.size(); ++i)
            for (int[] process : all)
                if (process[1] == found.get(i) && !found.contains(process[0])) found.add(process[0]);
        found.remove(0);
        return found;
    }

    private static void endPrograms() {
        List<Integer> programs = descendants();
        for (int pid : programs) android.os.Process.killProcess(pid);
        // Gone, or ended and only waiting to be noticed (its folder is then empty of a command line).
        long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(5);
        for (int pid : programs) {
            while (System.nanoTime() < end) {
                try {
                    if (Files.readAllBytes(new File("/proc/" + pid + "/cmdline").toPath()).length == 0) break;
                } catch (IOException gone) {
                    break;
                }
                android.os.SystemClock.sleep(20);
            }
        }
    }

    private static final File NOTHING = new File(File.separatorChar == '/' ? "/dev/null" : "NUL");  // (the tests run on a PC too)

    static void run(Context context, Path directory, String stage, List<String> args)
            throws IOException, InterruptedException {
        run(context, directory, stage, args, null);
    }

    // `progress` is told how far the program is, in hundredths, as it writes that to the log.
    static void run(Context context, Path directory, String stage, List<String> args, IntConsumer progress)
            throws IOException, InterruptedException {
        // The self-test APK runs each program under its tracer (selftest-trace.c): a call the system
        // call filter refuses is named in the log.
        File tracer = tool(context, "qilin_trace");
        if (BuildConfig.DEBUG && tracer.exists()) {
            List<String> traced = new ArrayList<>(args);
            traced.add(0, tracer.getPath());
            args = traced;
        }
        ProcessBuilder process = new ProcessBuilder(args);
        process.directory(directory.toFile());
        process.environment().put("TMPDIR", directory.toString());
        // An app has no home folder; zig's compiler wants one, and its caches, somewhere it can write.
        String home = context.getFilesDir().getPath();
        process.environment().put("HOME", home);
        process.environment().put("ZIG_GLOBAL_CACHE_DIR", home + "/zig-cache");
        process.environment().put("ZIG_LOCAL_CACHE_DIR", home + "/zig-cache");
        Path python = work(context).resolve("kit/python");
        String nativeDir = context.getApplicationInfo().nativeLibraryDir;
        process.environment().put("LD_LIBRARY_PATH", nativeDir);
        // On a phone that is hot already the lifter starts fewer workers (recomp/files.py).
        if (context.getSystemService(android.os.PowerManager.class).getCurrentThermalStatus() >= 3) process.environment().put("QILIN_LIFT_JOBS", "2");
        process.environment().put("LIBCAPSTONE_PATH", nativeDir);
        process.environment().put("QILIN_PYTHON", tool(context, "qilin_python").getPath());
        process.environment().put("QILIN_PYTHON_HOME", python.toString());
        process.environment().put("QILIN_SHADER_TRANSLATOR", tool(context, "qilin_shader_xlate").getPath());
        // Nothing to read: a program that reads its input ends at once instead of waiting for ever.
        process.redirectInput(ProcessBuilder.Redirect.from(NOTHING));
        process.redirectErrorStream(true);
        File own = new File(log(context).getPath() + "." + PROGRAMS.incrementAndGet());
        writeText(own.toPath(), "\n" + stage + "\n");
        try {
            run(process, own, stage, progress);
        } finally {
            intoLog(context, own);
        }
    }

    private static void run(ProcessBuilder process, File own, String stage, IntConsumer progress)
            throws IOException, InterruptedException {
        process.redirectOutput(ProcessBuilder.Redirect.appendTo(own));
        ToolOutput output = new ToolOutput(own.toPath());
        Process child;
        try {
            child = process.start();
        } catch (IOException e) {
            throw new IOException(stage + " could not start: " + e.getMessage(), e);
        }
        try {
            if (progress != null) {
                for (int shown = -1; !child.waitFor(1, TimeUnit.SECONDS);) {
                    for (String line : output.more()) {
                        int percent = output.progress(line);
                        if (percent >= 0 && percent != shown) progress.accept(shown = percent);
                    }
                }
            }
            int code = child.waitFor();
            if (Room.killed(code)) throw new KilledException(stage);
            if (code != 0) {
                String said = output.text();
                if (Room.outOfMemory(said)) throw new KilledException(stage);
                String reason = ToolOutput.reason(said);
                throw new ToolException(reason.isEmpty() ? stage + " failed (" + code + "). See the build log."
                    : stage + " failed: " + reason, reason);
            }
        } catch (InterruptedException e) {
            endPrograms();
            child.destroyForcibly();
            // Keep the job directory and lock until the native process has actually stopped.
            for (;;) {
                try {
                    child.waitFor();
                    break;
                } catch (InterruptedException repeated) {
                    e.addSuppressed(repeated);
                }
            }
            Thread.currentThread().interrupt();
            throw e;
        }
    }

    // For the long steps outside the compiler's queue: a program Android ended, for want of memory or for having too many
    // beside it, is started again after a moment; the lifter goes on from the files it has.
    static void runAgain(Context context, Path directory, String stage, List<String> args, IntConsumer progress)
            throws IOException, InterruptedException {
        for (int left = 2;; --left) {
            try {
                run(context, directory, stage, args, progress);
                return;
            } catch (KilledException e) {
                if (left == 0) throw e;
                appendLog(context, stage + ": ended by Android; again\n");
                Thread.sleep(PAUSE);
            }
        }
    }
    private static final long PAUSE = Long.getLong("qilin.pause", 5000);  // (shorter in tools/tests/android_build_test.py)

    static void checkDisc(Context context, File disc) throws IOException, InterruptedException {
        DeviceRecipe.checkDisc(context, work(context), disc);
    }

    interface LockedOperation {
        void run() throws IOException, InterruptedException;
    }

    private static void withBuildLock(Path root, LockedOperation operation) throws IOException, InterruptedException {
        try (FileChannel channel = FileChannel.open(root.resolve("build.lock"),
                StandardOpenOption.CREATE, StandardOpenOption.WRITE);
             FileLock lock = channel.tryLock()) {
            if (lock == null) throw new IOException("A build or game import is already running.");
            operation.run();
        } catch (OverlappingFileLockException e) {
            throw new IOException("A build or game import is already running.", e);
        }
    }

    private static String imageSelection(Context context) throws IOException {
        try {
            String selection = readText(work(context).resolve("image-selection"));
            if (!selection.matches("[01]:[0-9a-f-]{36}")) throw new IOException("Invalid imported game selection.");
            return selection;
        } catch (NoSuchFileException e) {
            return "";  // An image installed before imports used two destinations.
        }
    }

    private static Path imagePath(File original, String selection) {
        Path primary = original.toPath();
        return selection.startsWith("1:") ? primary.resolveSibling(".qilin-alternate").resolve(primary.getFileName()) : primary;
    }

    static File importedImage(Context context, File original) {
        try {
            return imagePath(original, imageSelection(context)).toFile();
        } catch (IOException e) {
            Log.w("QilinImport", "Cannot read the imported game selection", e);
            return work(context).resolve("unavailable-image").toFile();
        }
    }

    interface ImportCopy {
        // Copies into `temporary` what `marks` doesn't name yet.
        void copy(File temporary, CopyMarks marks) throws IOException, InterruptedException;
    }

    static final String STAGED = "disc.importing";

    private static String nextSelection(String selection) { return selection.startsWith("1:") ? "0:" : "1:"; }

    // `from`: the folder chosen. A copy that was cut off, or that failed or was stopped on the way, goes on from the files
    // it has when the same folder is chosen again.
    static void importImage(Context context, File original, String from, ImportCopy copy)
            throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            String selection = imageSelection(context);
            Path active = imagePath(original, selection);
            String nextSelection = nextSelection(selection) + UUID.randomUUID();
            Path next = imagePath(original, nextSelection);
            Path staged = next.resolveSibling(STAGED);
            Path receipt = root.resolve("image-selection.pending");
            Files.createDirectories(next.getParent());
            CopyMarks marks = new CopyMarks(root.resolve("copied"), from, staged);
            clearTree(next);

            boolean copied = false;
            try {
                copy.copy(staged.toFile(), marks);
                if (!Files.isDirectory(staged) && !presentFile(staged))
                    throw new IOException("The game copy is empty or missing.");
                Files.move(staged, next, StandardCopyOption.ATOMIC_MOVE);
                copied = true;
                writeWhole(receipt, nextSelection);
                Files.move(receipt, root.resolve("image-selection"), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            } catch (IOException | InterruptedException | RuntimeException error) {
                if (marks.begun() && (!marks.unfinished() || Room.full(error))) {
                    marks.discard();
                    discardFailedImport(staged, error);
                }
                discardFailedImport(receipt, error);
                if (copied) discardFailedImport(next, error);
                throw error;
            }
            try {
                marks.discard();
                Files.deleteIfExists(root.resolve("building"));  // (that was the other copy's)
                clearTree(active);
            } catch (IOException e) {
                Log.w("QilinImport", "Cannot remove the previous game copy", e);
            }
        });
    }

    private static void discardFailedImport(Path file, Exception failure) {
        try {
            clearTree(file);
        } catch (IOException error) {
            failure.addSuppressed(error);
        }
    }

    static void build(Context context, Consumer<String> progress) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            if (ready(context)) return;
            buildLocked(context, root, progress);
            Files.deleteIfExists(root.resolve("building"));
        });
    }

    // What the game takes on the device, in bytes: all of it, or only what a finished build no longer needs (the files
    // compiled and the compiler: the next app update then compiles everything again).
    static long size(Context context, File original, boolean all) {
        return size(parts(context, original, all));
    }

    static long size(Path folder) { return size(List.of(folder)); }

    private static long size(List<Path> parts) {
        long[] total = { 0 };
        for (Path part : parts) {
            try {
                Files.walkFileTree(part, new SimpleFileVisitor<Path>() {
                    @Override public FileVisitResult visitFile(Path file, BasicFileAttributes attributes) {
                        total[0] += attributes.size();
                        return FileVisitResult.CONTINUE;
                    }

                    @Override public FileVisitResult visitFileFailed(Path file, IOException error) { return FileVisitResult.CONTINUE; }
                });
            } catch (IOException | RuntimeException e) {
                Log.w("QilinBuild", "Cannot measure " + part.getFileName(), e);
            }
        }
        return total[0];
    }

    // The saves and settings are elsewhere (filesDir/qilin) and stay.
    static void remove(Context context, File original, boolean all) throws IOException, InterruptedException {
        withBuildLock(work(context), () -> {
            // (First what says that the game is ready: a removal that stops part way is no game to play.)
            Files.deleteIfExists(work(context).resolve("building"));
            if (all) {
                Files.deleteIfExists(work(context).resolve("complete"));
                Files.deleteIfExists(DeviceRecipe.identityFile(context).toPath());  // (nor one to build)
            }
            // The note that this game needs all of its code (left_out.hpp) outlives it: the next build is of the same game.
            Path full = gameDirectory(context).resolve(LIFT_FULL);
            String note = all && Files.exists(full) ? readText(full) : null;
            for (Path part : parts(context, original, all)) clearTree(part);
            if (note != null) writeWhole(Files.createDirectories(full.getParent()).resolve(LIFT_FULL), note);
        });
    }

    private static List<Path> parts(Context context, File original, boolean all) {
        Path root = work(context);
        List<Path> parts = new ArrayList<>(List.of(root.resolve("objects"), root.resolve("generated"), root.resolve("job"),
            root.resolve("selftest"), root.resolve("kit"), context.getFilesDir().toPath().resolve("zig-cache")));
        // Half a mod, whose copy the app's end cut off (GameFiles.stageMod): never one of the player's own.
        File[] games = new File(context.getFilesDir(), "qilin").listFiles();
        if (games != null) for (File game : games) parts.add(game.toPath().resolve("mod.importing"));
        if (all) {
            parts.addAll(List.of(root.resolve("game"), library(context).toPath(), root.resolve("image-selection"),
                root.resolve("image-selection.pending"), root.resolve("copied"), original.toPath(), original.toPath().resolveSibling(STAGED),
                original.toPath().resolveSibling(".qilin-alternate")));
        }
        return parts;
    }

    private static void clearTree(Path root) throws IOException {
        if (Files.notExists(root, LinkOption.NOFOLLOW_LINKS)) return;
        Files.walkFileTree(root, new SimpleFileVisitor<Path>() {
            @Override public FileVisitResult visitFile(Path file, BasicFileAttributes attributes) throws IOException {
                Files.delete(file);
                return FileVisitResult.CONTINUE;
            }

            @Override public FileVisitResult postVisitDirectory(Path directory, IOException error) throws IOException {
                if (error != null) throw error;
                Files.delete(directory);
                return FileVisitResult.CONTINUE;
            }
        });
    }

    private static final class BuildJob implements AutoCloseable {
        private final Path stage;

        BuildJob(Path stage) throws IOException {
            clearTree(stage);
            this.stage = Files.createDirectory(stage);
        }

        @Override public void close() throws IOException {
            clearTree(stage);
        }
    }

    // Which compilers may start, by the memory free at that moment: it was asked once, before the first, and a phone that
    // had little to give then compiled on one core for an hour.
    private static final class Turns {
        private static final long GROWING = TimeUnit.SECONDS.toNanos(10);  // until a compiler has taken most of its memory
        private final ActivityManager manager;
        private final android.os.PowerManager power;
        private final int cores = Runtime.getRuntime().availableProcessors();
        private final List<long[]> running = new ArrayList<>();  // when each started, and what it takes at its most
        private final Future<?> shaders;  // the translator at work beside them, or null

        Turns(Context context, Future<?> shaders) {
            this.shaders = shaders;
            manager = context.getSystemService(ActivityManager.class);
            power = context.getSystemService(android.os.PowerManager.class);
        }

        long available() {
            ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
            manager.getMemoryInfo(memory);
            return memory.availMem - memory.threshold;
        }

        private long promised() {
            long all = 0, now = System.nanoTime();
            for (long[] one : running) if (now - one[0] < GROWING) all += one[1];
            return all;
        }

        int heat() { return power.getCurrentThermalStatus(); }

        synchronized long[] take(long source) throws InterruptedException {
            long need = Room.compilerMemory(source);
            while (running.size() >= Room.atOnce(shaders == null || shaders.isDone() ? cores : cores - Room.shaderThreads(cores), heat())
                || !Room.fits(need, available(), promised(), running.size())) wait(1000);
            long[] turn = { System.nanoTime(), need };
            running.add(turn);
            return turn;
        }

        synchronized void give(long[] turn) {
            running.remove(turn);
            notifyAll();
        }
    }

    // Ends what a pool still runs, and waits for it.
    private static void endPool(ExecutorService pool) {
        pool.shutdownNow();
        boolean interrupted = Thread.interrupted();
        try {
            pool.awaitTermination(10, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            interrupted = true;
        }
        if (interrupted) Thread.currentThread().interrupt();
    }

    // Waits for the shaders' translator; false for one that Android ended beside the compilers, for want of memory.
    private static boolean translated(Future<?> shaders) throws IOException, InterruptedException {
        try {
            shaders.get();
            return true;
        } catch (ExecutionException e) {
            if (e.getCause() instanceof KilledException) return false;
            if (e.getCause() instanceof IOException) throw (IOException) e.getCause();
            throw new IOException("Translating the game's shaders failed: " + e.getCause(), e);
        }
    }

    // The headers that every file of a module begins with (its funcs.h), read by the compiler once and not some 125 times:
    // a seventh of the whole build's work, and the same object files to the byte. By the module's folder.
    private static java.util.Map<Path, Path> readHeaders(Context context, Path stage, String clang, List<String> flags, List<String> search,
            List<Path> sources) throws IOException, InterruptedException {
        java.util.Map<Path, Path> read = new java.util.HashMap<>();
        for (Path module : sources.stream().map(Path::getParent).distinct().collect(Collectors.toList())) {
            Path header = module.resolve("funcs.h"), made = stage.resolve("headers-" + read.size() + ".pch");
            if (!presentFile(header)) continue;
            List<String> command = new ArrayList<>(List.of(clang, "clang"));
            command.addAll(flags);
            command.addAll(search);
            command.addAll(List.of("-x", "c++-header", header.toString(), "-o", made.toString()));
            try {
                run(context, stage, "Reading " + module.getFileName() + "/funcs.h", command);
                read.put(module, made);
            } catch (KilledException | ToolException e) {
                appendLog(context, "each file reads its headers itself: " + e.getMessage() + "\n");
            }
        }
        return read;
    }

    // The generated code compiled and linked with the runtime into libmain.so in the stage folder:
    // the same steps for the game and for the self-test (which keeps nothing: cache is null).
    // Several files are compiled at a time, the largest first, as many as the cores and the memory free at that moment
    // allow; one compiled before (a build that was stopped, an app update that left it the same) is taken as it is.
    private static Path compileAndLink(Context context, Path kit, Path stage, Path generated, List<Path> sources,
            ObjectCache cache, Future<?> shaders, Consumer<String> progress) throws IOException, InterruptedException {
        String clang = tool(context, "qilin_clang").getPath();
        Path include = kit.resolve("sysroot/usr/include");
        List<String> flags = new ArrayList<>(List.of("--target=" + PLATFORM,
            "-std=c++23", "-O2", "-DNDEBUG", "-fPIC", "-ffp-contract=off", "-w", "-nostdinc"));
        flags.addAll(DeviceRecipe.compilerFlags());
        List<String> common = new ArrayList<>(flags);
        if (cache != null) {
            common.add(compilerId(context, kit));
            List<Path> headers;
            try (Stream<Path> entries = Files.walk(generated)) {
                headers = entries.filter(file -> file.toString().endsWith(".h")).sorted().collect(Collectors.toList());
            }
            for (Path header : headers) {
                common.add(generated.relativize(header).toString());
                common.add(ObjectCache.digest(header));
            }
        }
        String[] objects = new String[sources.size()], keys = new String[sources.size()];
        List<Integer> order = new ArrayList<>();
        for (int i = 0; i < sources.size(); ++i) {
            if (cache != null) {
                List<String> parts = new ArrayList<>(common);
                parts.add(generated.relativize(sources.get(i)).toString());
                parts.add(ObjectCache.digest(sources.get(i)));
                keys[i] = ObjectCache.key(parts);
                Path kept = cache.find(keys[i]);
                if (kept != null) {
                    objects[i] = kept.toString();
                    continue;
                }
            }
            order.add(i);
        }
        order.sort(Comparator.comparingLong((Integer i) -> -sources.get(i).toFile().length()));
        final int kept = sources.size() - order.size();
        long all = 0;
        for (int i : order) all += sources.get(i).toFile().length();
        int jobs = Math.max(1, Math.min(Runtime.getRuntime().availableProcessors(), order.size()));
        Turns turns = new Turns(context, shaders);
        appendLog(context, "Compiling " + order.size() + " files, " + jobs + " at a time where the memory allows, "
            + (turns.available() >> 20) + " MB free now (" + kept + " kept from an earlier build)\n");
        progress.accept(Room.compiling(kept, sources.size(), -1, turns.heat()));
        final long began = System.nanoTime();
        Room.Pace pace = new Room.Pace(all);
        List<String> search = List.of("-isystem", include.resolve("c++/v1").toString(),
            "-isystem", kit.resolve("clang/include").toString(),
            "-isystem", include.resolve(TRIPLE).toString(), "-isystem", include.toString(),
            "-I", kit.resolve("include").toString());
        java.util.Map<Path, Path> read = cache != null && order.size() < 8 ? java.util.Map.of() : readHeaders(context, stage, clang, flags, search, sources);
        List<List<String>> commands = new ArrayList<>(Collections.nCopies(sources.size(), null));
        ExecutorService pool = Executors.newFixedThreadPool(jobs);
        try {
            // (Each says which file is done, or, below zero, which one's compiler Android ended: -1 - its number.)
            ExecutorCompletionService<Integer> compiles = new ExecutorCompletionService<>(pool);
            for (int i : order) {
                String object = stage.resolve("chunk-" + i + ".o").toString();
                objects[i] = object;
                List<String> compile = new ArrayList<>(List.of(clang, "clang"));
                compile.addAll(flags);
                compile.addAll(search);
                Path headers = read.get(sources.get(i).getParent());
                if (headers != null) compile.addAll(List.of("-include-pch", headers.toString()));
                compile.addAll(List.of("-I", generated.toString(), "-c", sources.get(i).toString(), "-o", object));
                commands.set(i, compile);
                compiles.submit(() -> {
                    long[] turn = turns.take(sources.get(i).toFile().length());
                    try {
                        run(context, stage, "Compiling " + sources.get(i).getFileName(), compile);
                    } catch (KilledException e) {
                        return -1 - i;
                    } finally {
                        turns.give(turn);
                    }
                    if (cache != null) objects[i] = cache.keep(keys[i], new File(object).toPath()).toString();
                    return i;
                });
            }
            int done = kept, minutes = -1;
            long compiled = 0;
            List<Integer> again = new ArrayList<>();
            for (int ended = 0; ended < order.size(); ++ended) {
                int which;
                try {
                    Future<Integer> one;
                    // (While none is done: what the phone's heat changes is said at once.)
                    while ((one = compiles.poll(5, TimeUnit.SECONDS)) == null)
                        progress.accept(Room.compiling(done, sources.size(), minutes, turns.heat()));
                    which = one.get();
                } catch (ExecutionException e) {
                    if (e.getCause() instanceof IOException) throw (IOException) e.getCause();
                    throw new IOException("Compiling the game failed: " + e.getCause(), e);
                }
                if (shaders != null && shaders.isDone()) translated(shaders);  // (one that failed: said now, not in half an hour)
                if (which < 0) {
                    again.add(-1 - which);
                    continue;
                }
                ++done;
                compiled += sources.get(which).toFile().length();
                minutes = pace.minutesLeft(compiled, TimeUnit.NANOSECONDS.toSeconds(System.nanoTime() - began));
                progress.accept(Room.compiling(done, sources.size(), minutes, turns.heat()));
            }
            // Those whose compiler Android ended beside the others, for want of memory: one at a time.
            for (int i : again) {
                String name = sources.get(i).getFileName().toString();
                appendLog(context, name + ": its compiler was ended for want of memory; again on its own\n");
                runAgain(context, stage, "Compiling " + name, commands.get(i), null);
                if (cache != null) objects[i] = cache.keep(keys[i], new File(objects[i]).toPath()).toString();
                progress.accept(Room.compiling(++done, sources.size(), -1, turns.heat()));
            }
        } finally {
            // (After a failure or a stop: the compilers still running are ended, run's InterruptedException, before the
            // folder they write to is cleared.)
            endPool(pool);
        }
        progress.accept("Linking the game runtime…");
        Path abiLib = kit.resolve("sysroot/usr/lib").resolve(TRIPLE);
        Path apiLib = abiLib.resolve("33");
        Path output = stage.resolve("libmain.so");
        List<String> link = new ArrayList<>(List.of(clang, "ld.lld", "-m", X86_64 ? "elf_x86_64" : "aarch64linux",
            "-shared", "--no-undefined", "--eh-frame-hdr", "--pack-dyn-relocs=relr"));
        if (!X86_64) link.add("--fix-cortex-a53-843419");
        link.addAll(List.of("-z", "now", "-z", "relro", "-z", "max-page-size=16384", "-soname", "libmain.so",
            "-o", output.toString(), apiLib.resolve("crtbegin_so.o").toString()));
        link.addAll(List.of(objects));
        link.addAll(List.of("--whole-archive", kit.resolve("runtime.a").toString(),
            "--no-whole-archive", "-L" + apiLib, "-L" + abiLib,
            "-landroid", "-llog", "-lOpenSLES", "--start-group", "-l:libc++_static.a",
            "-l:libc++abi.a", "-l:libunwind.a", kit.resolve("builtins.a").toString(),
            "--end-group", "-ldl", "-lm", "-lc", apiLib.resolve("crtend_so.o").toString()));
        runAgain(context, stage, "Native linker", link, null);
        return output;
    }

    // The toolchain on this device, end to end, without the game: the lifter's Python with capstone
    // and lz4 (the lifter needs a game's code to lift, so it is only started), then the compiler and
    // the linker on link_check.cpp, the lifted code's stand-in, as a build runs them. CI runs it in an
    // emulator (a debug APK, LauncherActivity's qilin.selftest extra); no game data is needed.
    static void selfTest(Context context, Consumer<String> progress) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            beginLog(context, "Self-test\n");
            Path kit = root.resolve("kit");
            unpack(context, kit);
            try (BuildJob job = new BuildJob(root.resolve("selftest"))) {
                // The compiler on its own first, from this app's process (Android's system call
                // filter applies to it, not to a debugging shell's).
                run(context, job.stage, "Self-test compiler version", List.of(tool(context, "qilin_clang").getPath(), "version"));
                String python = tool(context, "qilin_python").getPath();
                String lift = kit.resolve("lift").toString();
                run(context, job.stage, "Self-test lifter", List.of(python, "-I", "-c",
                    "import sys, runpy; sys.path.insert(0, sys.argv.pop(1)); "
                    + "runpy.run_module('recomp', run_name='__main__', alter_sys=True)", lift, "--help"));
                // The lifter's worker processes start and answer (here that the file they are given isn't there).
                run(context, job.stage, "Self-test lifter workers", List.of(python, "-I", "-c",
                    "import collections, sys; sys.path.insert(0, sys.argv[1])\n"
                    + "from recomp import files\n"
                    + "with files.Workers(2) as workers:\n"
                    + "    assert len(workers.running) == 2\n"
                    + "    try: answers = list(workers.results(collections.deque([('no such file', 0, [])])))\n"
                    + "    except FileNotFoundError: print('two workers answer')\n"
                    + "    else: raise SystemExit(f'the workers gave {answers}')", lift));
                run(context, job.stage, "Self-test shader setup", List.of(
                    python, "-I", "-B", kit.resolve("gpu/build_shader_cache.py").toString(), "--help"));
                run(context, job.stage, "Self-test capstone and lz4", List.of(python, "-I", "-c",
                    "import capstone, lz4.block\n"
                    + "md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)\n"
                    + "assert next(md.disasm(bytes.fromhex('c0035fd6'), 0)).mnemonic == 'ret'\n"
                    + "data = b'qilin' * 100\n"
                    + "assert lz4.block.decompress(lz4.block.compress(data)) == data\n"
                    + "print('capstone', capstone.__version__, 'and lz4 work')"));
                Path generated = Files.createDirectory(job.stage.resolve("generated"));
                Path source = Files.copy(kit.resolve("selftest/link_check.cpp"), generated.resolve("link_check.cpp"));
                writeText(generated.resolve("funcs.h"), "#pragma once\n#include <nx/cpu.h>\n");  // (as a module's: readHeaders)
                Path output = compileAndLink(context, kit, job.stage, generated, List.of(source), null, null, progress);
                if (Files.size(output) == 0) throw new IOException("The self-test linked an empty library.");
            }
        });
    }

    // What a build that was cut off (the app or the phone ended under it) had no time to clear away: hundreds of MB, for
    // which a phone with little room left was refused the build that would have used them.
    private static void clearLeftovers(Path root) throws IOException {
        for (String name : List.of("job", "selftest", "game/shader-work")) clearTree(root.resolve(name));
        if (!Files.isDirectory(root.resolve("game"))) return;
        List<Path> packs;
        try (Stream<Path> found = Files.list(root.resolve("game"))) {
            packs = found.filter(file -> file.getFileName().toString().startsWith(".shader-pack-")).collect(Collectors.toList());
        }
        for (Path pack : packs) clearTree(pack);
    }

    private static void buildLocked(Context context, Path root, Consumer<String> progress)
            throws IOException, InterruptedException {
        Path kit = root.resolve("kit");
        Path done = root.resolve("complete");
        String input = inputId(context);
        final long start = System.nanoTime();
        final boolean fromNothing = Files.notExists(root.resolve("building")) && Files.notExists(root.resolve("generated"))
            && Files.notExists(root.resolve("objects")) && Files.notExists(gameDirectory(context).resolve("shaders.pack"));
        clearLeftovers(root);
        needRoom(context, root.toFile(), spaceNeeded(context), "the build");
        beginLog(context, "Preparing the game on this device\n");
        File disc = DeviceRecipe.input(context);
        progress.accept("Checking your game image…");
        checkDisc(context, disc);
        progress.accept("Preparing compiler files…");
        unpack(context, kit);
        writeWhole(root.resolve("building"), "");  // (begun: from here on there is something to go on from)
        try (BuildJob job = new BuildJob(root.resolve("job"))) {
            Path stage = job.stage;
            // Kept when the build stops part way (`job` is not): the lifter then finds its files as it left them
            // (its --stamp) and the build goes on with the compiler at once.
            Path generated = Files.createDirectories(root.resolve("generated"));
            progress.accept("Recompiling your game image…");
            ObjectCache cache = new ObjectCache(root.resolve("objects"));
            DeviceRecipe.prepare(context, disc, stage);
            // The shaders beside the other steps: the lifter's first minute keeps two processors busy at most, and the
            // translator begins with a while on one.
            Turns now = new Turns(context, null);
            boolean beside = Room.shadersBeside(Runtime.getRuntime().availableProcessors(), now.available(), now.heat());
            ExecutorService one = Executors.newSingleThreadExecutor();
            Path output;
            try {
                Callable<Void> translate = () -> {
                    DeviceRecipe.shaders(context, kit, stage, part -> { });
                    return null;
                };
                Future<?> shaders = beside && Room.shadersBesideLift(now.available()) ? one.submit(translate) : null;
                DeviceRecipe.generate(context, kit, stage, generated, progress);
                if (shaders != null && shaders.isDone() && !translated(shaders)) shaders = null;
                List<Path> sources;
                try (Stream<Path> entries = Files.walk(generated)) {
                    sources = entries.filter(file -> file.toString().endsWith(".cpp")).sorted()
                        .collect(Collectors.toList());
                }
                if (sources.size() < 2) throw new IOException("The recompiler did not generate game code.");
                if (shaders == null && beside) shaders = one.submit(translate);
                if (shaders == null) DeviceRecipe.shaders(context, kit, stage, progress);
                output = compileAndLink(context, kit, stage, generated, sources, cache, shaders, progress);
                if (shaders != null) {
                    if (!shaders.isDone()) progress.accept("Translating the game's shaders…");
                    if (!translated(shaders)) DeviceRecipe.shaders(context, kit, stage, progress);
                }
            } finally {
                endPool(one);
            }
            if (!input.equals(inputId(context))) throw new IOException("The game image changed during compilation.");
            if (Files.size(output) == 0) throw new IOException("Could not make the game runtime read-only.");
            force(output);
            if (!output.toFile().setReadOnly()) throw new IOException("Could not make the game runtime read-only.");
            Files.deleteIfExists(done);
            Files.move(output, library(context).toPath(), StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE);
            writeWhole(done, receipt(input, library(context)));
            if (fromNothing) writeText(root.resolve(TOOK), String.valueOf(Math.max(1, TimeUnit.NANOSECONDS.toMinutes(System.nanoTime() - start))));
            cache.trim();
        }
        try {
            clearTree(root.resolve("generated"));
        } catch (IOException e) {
            Log.w("QilinBuild", "Cannot remove the generated code", e);  // (it only takes room; the game is ready)
        }
    }
}
