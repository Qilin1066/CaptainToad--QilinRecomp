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
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorCompletionService;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.function.Consumer;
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

    private static void writeText(Path file, String contents) throws IOException {
        Files.write(file, contents.getBytes(StandardCharsets.UTF_8));
    }

    static boolean ready(Context context) {
        if (!installed(context)) return true;
        try {
            File built = library(context);
            return DeviceRecipe.identityFile(context).exists() && built.isFile() && built.length() > 0 &&
                   readText(work(context).resolve("complete")).equals(inputId(context));
        } catch (IOException e) {
            return false;
        }
    }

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
                }
            }
        }
        if (!kitComplete(kit)) throw new IOException("The compiler kit is incomplete. Reinstall the app.");
        writeText(marker, version);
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
        writeText(known, id);
        return id;
    }

    private static void appendLog(Context context, String text) throws IOException {
        Files.write(log(context).toPath(), text.getBytes(StandardCharsets.UTF_8), StandardOpenOption.CREATE, StandardOpenOption.APPEND);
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
        long kept = 0;
        try (Stream<Path> files = Files.list(work(context).resolve("objects"))) {
            for (Path file : (Iterable<Path>) files::iterator) kept += Files.size(file);
        } catch (IOException | RuntimeException none) {
            // (no earlier build)
        }
        return Math.max(Room.BUILD - kept, 512L << 20);
    }

    // A program Android ended (SIGKILL), for want of memory.
    static final class KilledException extends IOException {
        private static final long serialVersionUID = 1L;
        KilledException(String stage) {
            super(stage + " was stopped by Android: the device ran out of memory. Close other apps, then tap Build game again: "
                + "what is already compiled is kept.");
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

    static void run(Context context, Path directory, String stage, List<String> args)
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
        process.environment().put("LIBCAPSTONE_PATH", nativeDir);
        process.environment().put("QILIN_PYTHON", tool(context, "qilin_python").getPath());
        process.environment().put("QILIN_PYTHON_HOME", python.toString());
        process.environment().put("QILIN_SHADER_TRANSLATOR", tool(context, "qilin_shader_xlate").getPath());
        // Nothing to read: a program that reads its input ends at once instead of waiting for ever.
        process.redirectInput(ProcessBuilder.Redirect.from(new File("/dev/null")));
        process.redirectErrorStream(true);
        process.redirectOutput(ProcessBuilder.Redirect.appendTo(log(context)));
        Files.write(log(context).toPath(), ("\n" + stage + "\n").getBytes(StandardCharsets.UTF_8),
            StandardOpenOption.CREATE, StandardOpenOption.APPEND);
        Process child;
        try {
            child = process.start();
        } catch (IOException e) {
            throw new IOException(stage + " could not start: " + e.getMessage(), e);
        }
        try {
            int code = child.waitFor();
            if (Room.killed(code)) throw new KilledException(stage);
            if (code != 0) throw new IOException(stage + " failed (" + code + "). See the build log.");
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
        void copy(File temporary) throws IOException, InterruptedException;
    }

    static void importImage(Context context, File original, String stagingName, ImportCopy copy)
            throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            String selection = imageSelection(context);
            Path active = imagePath(original, selection);
            String nextSelection = (selection.startsWith("1:") ? "0:" : "1:") + UUID.randomUUID();
            Path next = imagePath(original, nextSelection);
            Path staged = next.resolveSibling(stagingName);
            Path receipt = root.resolve("image-selection.pending");
            Files.createDirectories(next.getParent());
            clearTree(staged);
            clearTree(next);

            boolean copied = false;
            try {
                copy.copy(staged.toFile());
                if (!Files.isDirectory(staged) && !presentFile(staged))
                    throw new IOException("The game copy is empty or missing.");
                Files.move(staged, next, StandardCopyOption.ATOMIC_MOVE);
                copied = true;
                writeText(receipt, nextSelection);
                Files.move(receipt, root.resolve("image-selection"), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            } catch (IOException | InterruptedException | RuntimeException error) {
                discardFailedImport(staged, error);
                discardFailedImport(receipt, error);
                if (copied) discardFailedImport(next, error);
                throw error;
            }
            try {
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
            if (!ready(context)) buildLocked(context, root, progress);
        });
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

    // The generated code compiled and linked with the runtime into libmain.so in the stage folder:
    // the same steps for the game and for the self-test (which keeps nothing: cache is null).
    // Several files are compiled at a time, the largest first, as many as the cores and the free memory allow; one
    // compiled before (a build that was stopped, an app update that left it the same) is taken as it is.
    private static Path compileAndLink(Context context, Path kit, Path stage, Path generated, List<Path> sources,
            ObjectCache cache, Consumer<String> progress) throws IOException, InterruptedException {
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
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        context.getSystemService(ActivityManager.class).getMemoryInfo(memory);
        int jobs = Room.compilers(memory.availMem - memory.threshold, DeviceRecipe.COMPILE_MEMORY_MB << 20,
            Runtime.getRuntime().availableProcessors(), order.size());
        appendLog(context, "Compiling " + order.size() + " files, " + jobs + " at a time (" + kept + " kept from an earlier build)\n");
        progress.accept("Compiling " + kept + " of " + sources.size() + " files…");
        List<List<String>> commands = new ArrayList<>(Collections.nCopies(sources.size(), null));
        ExecutorService pool = Executors.newFixedThreadPool(jobs);
        try {
            // (Each says -1, or which file it was that Android ended the compiler of.)
            ExecutorCompletionService<Integer> compiles = new ExecutorCompletionService<>(pool);
            for (int i : order) {
                String object = stage.resolve("chunk-" + i + ".o").toString();
                objects[i] = object;
                List<String> compile = new ArrayList<>(List.of(clang, "clang"));
                compile.addAll(flags);
                compile.addAll(List.of("-isystem", include.resolve("c++/v1").toString(),
                    "-isystem", kit.resolve("clang/include").toString(),
                    "-isystem", include.resolve(TRIPLE).toString(), "-isystem", include.toString(),
                    "-I", kit.resolve("include").toString(), "-I", generated.toString(),
                    "-c", sources.get(i).toString(), "-o", object));
                commands.set(i, compile);
                compiles.submit(() -> {
                    try {
                        run(context, stage, "Compiling " + sources.get(i).getFileName(), compile);
                    } catch (KilledException e) {
                        return i;
                    }
                    if (cache != null) objects[i] = cache.keep(keys[i], new File(object).toPath()).toString();
                    return -1;
                });
            }
            int done = kept;
            List<Integer> again = new ArrayList<>();
            for (int ended = 0; ended < order.size(); ++ended) {
                int stopped;
                try {
                    stopped = compiles.take().get();
                } catch (ExecutionException e) {
                    if (e.getCause() instanceof IOException) throw (IOException) e.getCause();
                    throw new IOException("Compiling the game failed: " + e.getCause(), e);
                }
                if (stopped >= 0) again.add(stopped);
                else progress.accept("Compiling " + ++done + " of " + sources.size() + " files…");
            }
            // Those whose compiler Android ended beside the others, for want of memory: one at a time.
            for (int i : again) {
                String name = sources.get(i).getFileName().toString();
                appendLog(context, name + ": its compiler was ended for want of memory; again on its own\n");
                run(context, stage, "Compiling " + name, commands.get(i));
                if (cache != null) objects[i] = cache.keep(keys[i], new File(objects[i]).toPath()).toString();
                progress.accept("Compiling " + ++done + " of " + sources.size() + " files…");
            }
        } finally {
            // (After a failure or a stop: the compilers still running are ended, run's InterruptedException, before the
            // folder they write to is cleared.)
            pool.shutdownNow();
            boolean interrupted = Thread.interrupted();
            try {
                pool.awaitTermination(10, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                interrupted = true;
            }
            if (interrupted) Thread.currentThread().interrupt();
        }
        progress.accept("Linking the game runtime…");
        Path abiLib = kit.resolve("sysroot/usr/lib").resolve(TRIPLE);
        Path apiLib = abiLib.resolve("33");
        Path output = stage.resolve("libmain.so");
        List<String> link = new ArrayList<>(List.of(clang, "ld.lld", "-m", X86_64 ? "elf_x86_64" : "aarch64linux",
            "-shared", "--no-undefined", "--eh-frame-hdr"));
        if (!X86_64) link.add("--fix-cortex-a53-843419");
        link.addAll(List.of("-z", "now", "-z", "relro", "-z", "max-page-size=16384", "-soname", "libmain.so",
            "-o", output.toString(), apiLib.resolve("crtbegin_so.o").toString()));
        link.addAll(List.of(objects));
        link.addAll(List.of("--whole-archive", kit.resolve("runtime.a").toString(),
            "--no-whole-archive", "-L" + apiLib, "-L" + abiLib,
            "-landroid", "-llog", "-lOpenSLES", "--start-group", "-l:libc++_static.a",
            "-l:libc++abi.a", "-l:libunwind.a", kit.resolve("builtins.a").toString(),
            "--end-group", "-ldl", "-lm", "-lc", apiLib.resolve("crtend_so.o").toString()));
        run(context, stage, "Native linker", link);
        return output;
    }

    // The toolchain on this device, end to end, without the game: the lifter's Python with capstone
    // and lz4 (the lifter needs a game's code to lift, so it is only started), then the compiler and
    // the linker on link_check.cpp, the lifted code's stand-in, as a build runs them. CI runs it in an
    // emulator (a debug APK, LauncherActivity's qilin.selftest extra); no game data is needed.
    static void selfTest(Context context, Consumer<String> progress) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            writeText(log(context).toPath(), "Self-test\n");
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
                Path output = compileAndLink(context, kit, job.stage, generated, List.of(source), null, progress);
                if (Files.size(output) == 0) throw new IOException("The self-test linked an empty library.");
            }
        });
    }

    private static void buildLocked(Context context, Path root, Consumer<String> progress)
            throws IOException, InterruptedException {
        Path kit = root.resolve("kit");
        Path done = root.resolve("complete");
        String input = inputId(context);
        needRoom(context, root.toFile(), spaceNeeded(context), "the build");
        writeText(log(context).toPath(), "Preparing the game on this device\n");
        File disc = DeviceRecipe.input(context);
        progress.accept("Checking your game image…");
        checkDisc(context, disc);
        progress.accept("Preparing compiler files…");
        unpack(context, kit);
        try (BuildJob job = new BuildJob(root.resolve("job"))) {
            Path stage = job.stage;
            Path generated = Files.createDirectory(stage.resolve("generated"));
            progress.accept("Recompiling your game image…");
            DeviceRecipe.generate(context, disc, kit, stage, generated);
            List<Path> sources;
            try (Stream<Path> entries = Files.walk(generated)) {
                sources = entries.filter(file -> file.toString().endsWith(".cpp")).sorted()
                    .collect(Collectors.toList());
            }
            if (sources.size() < 2) throw new IOException("The recompiler did not generate game code.");
            ObjectCache cache = new ObjectCache(root.resolve("objects"));
            Path output = compileAndLink(context, kit, stage, generated, sources, cache, progress);
            if (!input.equals(inputId(context))) throw new IOException("The game image changed during compilation.");
            if (Files.size(output) == 0 || !output.toFile().setReadOnly())
                throw new IOException("Could not make the game runtime read-only.");
            Path receipt = stage.resolve("complete");
            writeText(receipt, input);
            Files.deleteIfExists(done);
            Files.move(output, library(context).toPath(), StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE);
            Files.move(receipt, done, StandardCopyOption.ATOMIC_MOVE);
            cache.trim();
        }
    }
}
