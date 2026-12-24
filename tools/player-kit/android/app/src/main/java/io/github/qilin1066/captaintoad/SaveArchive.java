package io.github.qilin1066.captaintoad;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.List;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

// The launcher's saves zip (Back up saves, Restore saves): the game's save, the copies kept of earlier ones and the
// settings, out of the game's data folder. A restored save goes to the folder the game itself puts in place at its next
// start, with a copy of the save it replaces (runtime/save). Plain Java, no Android classes:
// tools/tests/android/SaveArchiveTest.java runs it on a desktop JVM.
final class SaveArchive {
    private SaveArchive() {}

    static final String PREFIX = "captaintoad/", SAVE = "GameData.bin", SETTINGS = "captaintoad.ini";
    private static final long LARGEST = 8L << 20;  // (the game's save is 32 KB)
    private static final int MOST = 2000;

    // The name a zip's entry stands for in the data folder, or null for one a backup never writes.
    static String relative(String name) {
        if (!name.startsWith(PREFIX)) return null;
        String rest = name.substring(PREFIX.length());
        if (rest.equals(SETTINGS) || rest.equals("save/" + SAVE)) return rest;
        return rest.matches("save-backup-[^/\\\\:\\x00-\\x1f]{1,120}/" + SAVE.replace(".", "\\.")) && !rest.contains("..") ? rest : null;
    }

    // Returns how many files it wrote: 0, there is no save yet.
    static int write(Path data, OutputStream out) throws IOException {
        List<String> names = new ArrayList<>();
        if (Files.isRegularFile(data.resolve("save/" + SAVE))) names.add("save/" + SAVE);
        if (Files.isDirectory(data)) {
            try (DirectoryStream<Path> folders = Files.newDirectoryStream(data, "save-backup-*")) {
                for (Path folder : folders)
                    if (Files.isRegularFile(folder.resolve(SAVE))) names.add(folder.getFileName() + "/" + SAVE);
            }
        }
        if (names.isEmpty()) return 0;
        if (Files.isRegularFile(data.resolve(SETTINGS))) names.add(SETTINGS);
        java.util.Collections.sort(names);
        int written = 0;
        try (ZipOutputStream zip = new ZipOutputStream(out)) {
            for (String name : names) {
                if (relative(PREFIX + name) == null) continue;
                zip.putNextEntry(new ZipEntry(PREFIX + name));
                Files.copy(data.resolve(name), zip);
                zip.closeEntry();
                ++written;
            }
        }
        return written;
    }

    // A backup read back into `data`, all of it into a folder of its own first, so a damaged or foreign file changes
    // nothing. A copy of an earlier save that is there already stays as it is. Returns whether it held a save to play.
    static boolean restore(InputStream in, Path data) throws IOException {
        Files.createDirectories(data);
        Path staging = data.resolve("saves.restoring");
        clear(staging);
        List<String> names = new ArrayList<>();
        try {
            try (ZipInputStream zip = new ZipInputStream(in)) {
                byte[] buffer = new byte[65536];
                for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                    if (entry.isDirectory()) continue;
                    String name = relative(entry.getName());
                    if (name == null || names.contains(name) || names.size() >= MOST)
                        throw new IOException("This isn't a saves file made by this app.");
                    Path staged = staging.resolve(name);
                    Files.createDirectories(staged.getParent());
                    long size = 0;
                    try (OutputStream file = Files.newOutputStream(staged)) {
                        for (int n; (n = zip.read(buffer)) != -1;) {
                            if ((size += n) > LARGEST) throw new IOException("This isn't a saves file made by this app.");
                            file.write(buffer, 0, n);
                        }
                    }
                    names.add(name);
                }
            }
            if (names.isEmpty()) throw new IOException("This saves file holds no saves.");
            boolean save = false;
            for (String name : names) {
                if (name.startsWith("save/")) {
                    // The game's own import, put in place at its next start.
                    Path queued = data.resolve("save-import");
                    clear(queued);
                    clear(data.resolve("save-import.previous"));
                    Files.createDirectories(queued);
                    move(staging.resolve(name), queued.resolve(SAVE));
                    save = true;
                } else if (name.equals(SETTINGS)) {
                    move(staging.resolve(name), data.resolve(SETTINGS));
                } else {
                    Path to = data.resolve(name);
                    if (Files.exists(to.getParent())) continue;
                    Files.createDirectories(to.getParent());
                    move(staging.resolve(name), to);
                }
            }
            return save;
        } finally {
            clear(staging);
        }
    }

    private static void move(Path from, Path to) throws IOException {
        Files.move(from, to, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
    }
    private static void clear(Path folder) throws IOException {
        if (!Files.exists(folder)) return;
        try (Stream<Path> all = Files.walk(folder)) {
            for (Path p : (Iterable<Path>) all.sorted(java.util.Comparator.reverseOrder())::iterator) Files.delete(p);
        }
    }
}
