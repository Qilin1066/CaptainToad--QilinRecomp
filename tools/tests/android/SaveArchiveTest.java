package io.github.qilin1066.captaintoad;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

// The launcher's saves zip (SaveArchive.java), written and read back on a desktop JVM (android_saves_test.py runs it).
public final class SaveArchiveTest {
    private static int failures;
    private static void check(boolean ok, String what) {
        System.out.println((ok ? "ok " : "FAIL ") + what);
        if (!ok) ++failures;
    }
    private static void put(Path file, String text) throws IOException {
        Files.createDirectories(file.getParent());
        Files.write(file, text.getBytes(StandardCharsets.UTF_8));
    }
    private static String read(Path file) throws IOException {
        return new String(Files.readAllBytes(file), StandardCharsets.UTF_8);
    }
    private static byte[] zip(String... namesAndTexts) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(bytes)) {
            for (int i = 0; i < namesAndTexts.length; i += 2) {
                zip.putNextEntry(new ZipEntry(namesAndTexts[i]));
                zip.write(namesAndTexts[i + 1].getBytes(StandardCharsets.UTF_8));
                zip.closeEntry();
            }
        }
        return bytes.toByteArray();
    }
    private static boolean refused(byte[] archive, Path data) {
        try {
            SaveArchive.restore(new ByteArrayInputStream(archive), data);
            return false;
        } catch (IOException e) {
            return true;
        }
    }

    public static void main(String[] args) throws Exception {
        Path root = java.nio.file.Paths.get(args[0]), phone = root.resolve("phone"), other = root.resolve("other");
        check(SaveArchive.write(phone, new ByteArrayOutputStream()) == 0, "no save yet: nothing to back up");
        put(phone.resolve("save/GameData.bin"), "chapter 3");
        put(phone.resolve("save-backup-20261224-120000--auto/GameData.bin"), "chapter 2");
        put(phone.resolve("captaintoad.ini"), "volume = 40");
        put(phone.resolve("captaintoad.log"), "log");
        put(phone.resolve("fonts/a.ttf"), "font");
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        check(SaveArchive.write(phone, out) == 3, "the save, the earlier copy and the settings, nothing else");

        // A family's: the others' saves and names come along.
        Path family = root.resolve("family"), tablet = root.resolve("tablet");
        put(family.resolve("players/3/save/GameData.bin"), "Mia's");
        put(family.resolve("players/3/save-backup-20261224-120000/GameData.bin"), "Mia's before");
        put(family.resolve("players/3/save.work/GameData.bin"), "half written");
        put(family.resolve("players/3/name.txt"), "Mia");
        put(family.resolve("players/1/name.txt"), "Papa");
        put(family.resolve("players/removed-2-20261224/save/GameData.bin"), "gone");
        ByteArrayOutputStream all = new ByteArrayOutputStream();
        check(SaveArchive.saves(family).size() == 2 && SaveArchive.write(family, all) == 4, "another player's save is enough for a backup");
        put(tablet.resolve("players/3/save/GameData.bin"), "Mia's older");
        check(SaveArchive.restore(new ByteArrayInputStream(all.toByteArray()), tablet)
              && read(tablet.resolve("players/3/save-import/GameData.bin")).equals("Mia's")
              && read(tablet.resolve("players/3/save/GameData.bin")).equals("Mia's older")
              && read(tablet.resolve("players/3/save-backup-20261224-120000/GameData.bin")).equals("Mia's before")
              && read(tablet.resolve("players/3/name.txt")).equals("Mia") && read(tablet.resolve("players/1/name.txt")).equals("Papa")
              && !Files.exists(tablet.resolve("save-import")), "each player's save goes back to that player");
        check(refused(zip("captaintoad/players/9/save/GameData.bin", "x"), tablet) && refused(zip("captaintoad/players/1/save/GameData.bin", "x"), tablet)
              && refused(zip("captaintoad/players/2/../../evil/GameData.bin", "x"), tablet)
              && refused(zip("captaintoad/players/2/save-backup-../GameData.bin", "x"), tablet), "no player's folder but those the game knows");

        put(other.resolve("save/GameData.bin"), "older");
        put(other.resolve("save-import/GameData.bin"), "queued before");
        check(SaveArchive.restore(new ByteArrayInputStream(out.toByteArray()), other), "the backup holds a save");
        check(read(other.resolve("save-import/GameData.bin")).equals("chapter 3"), "queued for the game's next start");
        check(read(other.resolve("save/GameData.bin")).equals("older"), "the save there is left for the game to back up");
        check(read(other.resolve("save-backup-20261224-120000--auto/GameData.bin")).equals("chapter 2"), "the earlier copy comes too");
        check(read(other.resolve("captaintoad.ini")).equals("volume = 40"), "and the settings");
        check(!Files.exists(other.resolve("saves.restoring")), "no staging folder left behind");

        put(other.resolve("save-backup-20261224-120000--auto/GameData.bin"), "own");
        SaveArchive.restore(new ByteArrayInputStream(out.toByteArray()), other);
        check(read(other.resolve("save-backup-20261224-120000--auto/GameData.bin")).equals("own"), "a copy already there stays");

        check(refused(zip("../evil", "x"), other) && refused(zip("captaintoad/../../evil", "x"), other)
              && refused(zip("captaintoad/save-backup-..\\x/GameData.bin", "x"), other), "paths out of the folder are refused");
        check(refused(zip("captaintoad/fonts/a.ttf", "x"), other), "a file a backup never holds is refused");
        check(refused(zip("captaintoad/save/GameData.bin", "new", "other", "y"), other)
              && read(other.resolve("save-import/GameData.bin")).equals("chapter 3"), "a refused file changes nothing");
        check(refused(zip(), other) && refused("not a zip".getBytes(StandardCharsets.UTF_8), other), "an empty zip, or none, is refused");
        // One cut short anywhere, also just between two of its files: nothing changes, and it is said as such.
        byte[] whole = out.toByteArray();
        int list = 0;  // (where the zip's own list of its files begins)
        while (!(whole[list] == 'P' && whole[list + 1] == 'K' && whole[list + 2] == 1 && whole[list + 3] == 2)) ++list;
        put(other.resolve("captaintoad.ini"), "mine");
        int taken = 0, unclear = 0;
        for (int n = 40; n <= list; ++n)
            try {
                SaveArchive.restore(new ByteArrayInputStream(java.util.Arrays.copyOf(whole, n)), other);
                ++taken;
            } catch (IOException e) {
                if (!e.getMessage().startsWith("The saves file can't be read")) ++unclear;
            }
        check(taken == 0 && unclear == 0 && read(other.resolve("captaintoad.ini")).equals("mine"), "a backup cut short is refused, wherever the cut (" + taken + ", " + unclear + ")");
        byte[] letters = zip("captaintoad/save/GameData.bin", "x");
        letters[35] = (byte) 0xFF;  // (in the first file's name)
        letters[7] |= 8;            // (whose letters are UTF-8)
        check(refused(letters, other), "a name in no known letters is refused");
        if (failures != 0) throw new AssertionError(failures + " save archive checks failed");
    }
}
