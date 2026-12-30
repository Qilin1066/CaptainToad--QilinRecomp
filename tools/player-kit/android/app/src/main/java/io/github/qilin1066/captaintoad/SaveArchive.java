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
import java.util.zip.ZipOutputStream;

// The launcher's saves zip (Back up saves, Restore saves): the game's save, the copies kept of earlier ones and the
// settings, out of the game's data folder. A restored save goes to the folder the game itself puts in place at its next
// start, with a copy of the save it replaces (runtime/save). The other players' too: each has such a folder of their own
// (players/2 to players/8) with their name. Plain Java, no Android classes:
// tools/tests/android/SaveArchiveTest.java runs it on a desktop JVM.
final class SaveArchive {
    private SaveArchive() {}

    static final String PREFIX = "captaintoad/", SAVE = "GameData.bin", SETTINGS = "captaintoad.ini", NAME = "name.txt";
    private static final long LARGEST = 8L << 20;  // (the game's save is 32 KB)
    private static final int MOST = 2000;
    private static final java.util.regex.Pattern PLAYER = java.util.regex.Pattern.compile("(players/([1-8])/)(.*)");

    // The name a zip's entry stands for in the data folder, or null for one a backup never writes.
    static String relative(String name) {
        if (!name.startsWith(PREFIX)) return null;
        String rest = name.substring(PREFIX.length());
        if (rest.equals(SETTINGS)) return rest;
        java.util.regex.Matcher player = PLAYER.matcher(rest);
        if (player.matches()) {
            if (player.group(3).equals(NAME)) return rest;
            // (The first player's save is the data folder's own.)
            return !player.group(2).equals("1") && save(player.group(3)) ? rest : null;
        }
        return save(rest) ? rest : null;
    }
    private static boolean save(String rest) {
        return rest.equals("save/" + SAVE) || rest.matches("save-backup-[^/\\\\:\\x00-\\x1f]{1,120}/" + SAVE.replace(".", "\\.")) && !rest.contains("..");
    }

    // One player's save and the copies of earlier ones, `at` where they lie in the data folder.
    private static void saves(Path data, String at, List<String> names) throws IOException {
        Path own = data.resolve(at);
        if (Files.isRegularFile(own.resolve("save/" + SAVE))) names.add(at + "save/" + SAVE);
        if (!Files.isDirectory(own)) return;
        try (DirectoryStream<Path> folders = Files.newDirectoryStream(own, "save-backup-*")) {
            for (Path folder : folders)
                if (Files.isRegularFile(folder.resolve(SAVE))) names.add(at + folder.getFileName() + "/" + SAVE);
        }
    }
    // Every player's.
    static List<String> saves(Path data) throws IOException {
        List<String> names = new ArrayList<>();
        saves(data, "", names);
        for (int n = 2; n <= 8; ++n) saves(data, "players/" + n + "/", names);
        return names;
    }

    // Returns how many files it wrote: 0, there is no save yet.
    static int write(Path data, OutputStream out) throws IOException {
        List<String> names = saves(data);
        if (names.isEmpty()) return 0;
        for (int n = 1; n <= 8; ++n)
            if (Files.isRegularFile(data.resolve("players/" + n + "/" + NAME))) names.add("players/" + n + "/" + NAME);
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
            try (GameFiles.WholeZip zip = new GameFiles.WholeZip(in)) {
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
                if (!names.isEmpty()) zip.check();
            } catch (IllegalArgumentException | java.util.zip.ZipException | java.io.EOFException e) {  // (names in no known letters; damaged; cut short)
                throw new IOException("The saves file can't be read: it is damaged or incomplete.", e);
            }
            if (names.isEmpty()) throw new IOException("This saves file holds no saves.");
            boolean save = false;
            for (String name : names) {
                if (name.endsWith("/" + NAME)) {
                    Files.createDirectories(data.resolve(name).getParent());
                    move(staging.resolve(name), data.resolve(name));
                } else if (name.endsWith("save/" + SAVE)) {
                    // The game's own import, put in place at its next start (another player's: the next with their save).
                    Path own = data.resolve(name).getParent().getParent(), queued = own.resolve("save-import");
                    clear(queued);
                    clear(own.resolve("save-import.previous"));
                    Files.deleteIfExists(own.resolve("save-import.done"));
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
