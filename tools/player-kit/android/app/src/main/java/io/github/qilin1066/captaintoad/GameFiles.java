package io.github.qilin1066.captaintoad;

import java.io.IOException;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.stream.Stream;

// The mods and screenshots in the game's data folder, which only this app can reach. Plain Java, no Android classes:
// tools/tests/android/LauncherRulesTest.java runs it on a desktop JVM.
final class GameFiles {
    private GameFiles() {}

    static List<String> mods(Path data) {
        List<String> names = new ArrayList<>();
        for (Path mod : all(data.resolve("mods"), "*")) if (Files.isDirectory(mod)) names.add(mod.getFileName().toString());
        return names;
    }
    static List<Path> screenshots(Path data) {
        List<Path> files = all(data.resolve("screenshots"), "*.png");
        files.removeIf(file -> !Files.isRegularFile(file));
        return files;
    }
    private static List<Path> all(Path folder, String which) {
        List<Path> found = new ArrayList<>();
        if (!Files.isDirectory(folder)) return found;
        try (DirectoryStream<Path> files = Files.newDirectoryStream(folder, which)) {
            for (Path file : files) found.add(file);
        } catch (IOException | java.nio.file.DirectoryIteratorException e) {
            // (what was found so far)
        }
        java.util.Collections.sort(found);
        return found;
    }

    // A mod is copied beside the mods and put among them whole: the game never sees half of one.
    static Path stageMod(Path data) throws IOException {
        Path staged = data.resolve("mod.importing"), before = data.resolve("mod.replaced");
        clear(staged);
        // The app ended while putMod had one mod out of its place: back with it, unless the new one got there.
        for (Path mod : all(before, "*")) {
            Path place = data.resolve("mods").resolve(mod.getFileName());
            if (!Files.exists(place)) Files.move(mod, place);
        }
        clear(before);
        return Files.createDirectories(staged);
    }
    // One of the same name is replaced (a newer version of it). Returns the name it got.
    static String putMod(Path data, Path staged, String name) throws IOException {
        String called = folderName(name);
        Path mod = Files.createDirectories(data.resolve("mods")).resolve(called);
        // The one it replaces goes only once the new one is in its place.
        Path before = data.resolve("mod.replaced"), old = before.resolve(called);
        clear(before);
        if (Files.exists(mod)) Files.move(mod, Files.createDirectories(before).resolve(called));
        try {
            Files.move(staged, mod);
        } catch (IOException e) {
            if (Files.exists(old) && !Files.exists(mod)) Files.move(old, mod);
            throw e;
        }
        clear(before);
        return called;
    }
    // What a mod is called by a folder on the way to its romfs: `before`, the name found so far, where the folder's own
    // says nothing. Two mods packed for the console are both atmosphere/contents/<the game's ID>: called after that, the
    // second took the first one's place.
    static String modName(String folder, String before) {
        return folder == null || folder.matches("(?i)romfs|atmosphere|contents|mods?|sdcard|downloads?|(0x)?[0-9a-f]{16}") ? before : folder;
    }
    // The romfs folders that make up one mod: the game's own and, beside it, those of its add-on content, whose folders
    // the game knows by their ID (mods/<name>/01009BF0072D5001/romfs; runtime/src/mod_files.hpp).
    static final class Parts {
        private String mod;  // the folder they are all in
        private final java.util.Map<String, String> taken = new java.util.HashMap<>();

        // Where a romfs folder goes in the mod, by the folders it is in ("Hat/contents/<ID>/"), or null: it is another mod's,
        // or for another version of the game, and isn't mixed into this one.
        String place(String around) {
            java.util.regex.Matcher id = ID_LAST.matcher(around);
            String in = id.matches() ? java.util.Objects.requireNonNullElse(id.group(1), "") : around, title = id.matches() ? id.group(2).toUpperCase(java.util.Locale.ROOT) : "";
            if (mod == null) mod = in;
            String place = title.startsWith("01009BF0072D5") ? title + "/romfs" : "romfs";
            return mod.equals(in) && taken.computeIfAbsent(place, p -> around).equals(around) ? place : null;
        }
        boolean none() { return mod == null; }
    }
    private static final java.util.regex.Pattern ID_LAST = java.util.regex.Pattern.compile("(.*/)?([0-9a-fA-F]{16})/");

    // A whole zip has its list of files after the last of them, so that looking for one more never meets the end. One cut
    // short just there does, and nothing else tells it from a zip of fewer files.
    static final class WholeZip extends java.util.zip.ZipInputStream {
        private boolean ended;
        WholeZip(java.io.InputStream from) {
            super(from);
            in = new java.io.PushbackInputStream(from, 512) {  // (what the class itself puts there)
                @Override public int read(byte[] to, int at, int most) throws IOException {
                    int n = super.read(to, at, most);
                    ended |= n < 0;
                    return n;
                }
            };
        }
        void check() throws java.io.EOFException { if (ended) throw new java.io.EOFException(); }
    }

    // The mod in a zip file, as most are downloaded, put into `staged` as its romfs. Returns what the mod is called: by
    // the folders in the zip, or else by the zip's own name.
    static String unzipMod(java.io.InputStream in, Path staged, String zip) throws IOException {
        String none = "This file holds no mod: it must be a zip file with a romfs folder in it.";
        Parts mod = new Parts();
        String called = modName(zip == null ? null : zip.replaceFirst("(?i)\\.zip$", ""), "");
        java.util.Set<Path> made = new java.util.HashSet<>();
        try (WholeZip files = new WholeZip(in)) {
            byte[] buffer = new byte[1 << 16];
            for (java.util.zip.ZipEntry entry = files.getNextEntry(); entry != null; entry = files.getNextEntry()) {
                if (entry.isDirectory()) continue;
                String name = entry.getName().replace('\\', '/');
                java.util.regex.Matcher parts = IN_ROMFS.matcher(name);
                if (!parts.matches()) continue;
                boolean first = mod.none();
                String place = mod.place(parts.group(1));
                if (place == null) continue;
                if (first) for (String folder : parts.group(1).split("/")) if (!folder.isEmpty()) called = modName(folder, called);
                Path file = staged.resolve(place);
                for (String part : parts.group(2).split("/")) {
                    if (part.isEmpty() || part.equals(".") || part.equals("..") || part.indexOf('\0') >= 0) throw new IOException(none);
                    file = file.resolve(part);
                }
                if (!made.add(file)) throw new IOException(none);
                Files.createDirectories(file.getParent());
                try (java.io.OutputStream out = Files.newOutputStream(file)) {
                    for (int n; (n = files.read(buffer)) != -1;) out.write(buffer, 0, n);
                }
            }
            if (!mod.none()) files.check();
        } catch (IllegalArgumentException | java.util.zip.ZipException | java.io.EOFException e) {  // (names in no known letters; damaged; cut short)
            throw new IOException("The zip file can't be read: it is damaged or incomplete. Download it again.", e);
        }
        if (mod.none()) throw new IOException(none);
        return called;
    }
    private static final java.util.regex.Pattern IN_ROMFS = java.util.regex.Pattern.compile("((?:[^/]+/){0,5}?)(?i:romfs)/(.+)");
    // For a mod without any: "Mod", or the first "Mod 2", "Mod 3" that isn't there.
    static String freeName(Path data) {
        java.util.Set<String> there = new java.util.HashSet<>(mods(data));
        String name = "Mod";
        for (int n = 2; there.contains(name) || there.contains(name + ".off"); ++n) name = "Mod " + n;
        return name;
    }
    static void removeMod(Path data, String name) throws IOException {
        if (mods(data).contains(name)) clear(data.resolve("mods").resolve(name));
    }
    // A folder's name to show and to keep: no separators, no hidden folder, none the game takes for a mod turned off (".off").
    static String folderName(String name) {
        String called = name == null ? "" : name.replaceAll("[/\\\\:*?\"<>|\\x00-\\x1f]", " ").trim();
        while (called.startsWith(".")) called = called.substring(1).trim();
        while (called.endsWith(".") || called.toLowerCase(java.util.Locale.ROOT).endsWith(".off"))
            called = called.substring(0, called.lastIndexOf('.')).trim();
        called = called.trim();
        return called.isEmpty() ? "Mod" : called;
    }

    static void clear(Path folder) throws IOException {
        if (!Files.exists(folder)) return;
        try (Stream<Path> all = Files.walk(folder)) {
            for (Path p : (Iterable<Path>) all.sorted(java.util.Comparator.reverseOrder())::iterator) Files.delete(p);
        }
    }
}
