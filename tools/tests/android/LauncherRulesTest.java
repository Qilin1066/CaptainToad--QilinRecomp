package io.github.qilin1066.captaintoad;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

// What the Android app decides without a device: the space and memory a copy or build needs, the Vulkan version
// and the compiled files it keeps (tools/tests/android_saves_test.py).
final class LauncherRulesTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static byte[] zip(String... names) throws java.io.IOException {
        java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
        try (java.util.zip.ZipOutputStream out = new java.util.zip.ZipOutputStream(bytes)) {
            for (String name : names) {
                out.putNextEntry(new java.util.zip.ZipEntry(name));
                if (!name.endsWith("/")) out.write(name.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                out.closeEntry();
            }
        }
        return bytes.toByteArray();
    }
    // The name the mod gets, or what is wrong.
    private static String unzip(Path data, String zip, byte[] bytes) throws java.io.IOException {
        Path staged = GameFiles.stageMod(data);
        try {
            return GameFiles.unzipMod(new java.io.ByteArrayInputStream(bytes), staged, zip);
        } catch (java.io.IOException e) {
            return "! " + e.getMessage();
        }
    }
    private static void unzip(Path data) throws java.io.IOException {
        Path romfs = data.resolve("mod.importing/romfs");
        check(unzip(data, "hat-1.2.zip", zip("readme.txt", "atmosphere/", "atmosphere/contents/01009BF0072D4000/romfs/ObjectData/Hat.szs")).equals("hat-1.2")
            && Files.exists(romfs.resolve("ObjectData/Hat.szs")) && !Files.exists(data.resolve("mod.importing/readme.txt")), "a mod's zip");
        check(unzip(data, "download.zip", zip("Red hat/RomFS/a.szs", "Red hat/RomFS/b/c.szs", "Blue hat/romfs/a.szs")).equals("Red hat")
            && Files.exists(romfs.resolve("b/c.szs")), "one mod of two, by its folder's name");
        String contents = "atmosphere/contents/", add_on = "01009BF0072D5001/romfs/StageData/Course.szs";
        Path added = data.resolve("mod.importing/" + add_on);
        check(unzip(data, "My mod.zip", zip(contents + add_on.replace("BF", "bf"))).equals("My mod") && Files.exists(added) && !Files.exists(romfs),
            "a mod for the add-on content alone");
        check(unzip(data, "My mod.zip", zip(contents + "01009BF0072D4000/romfs/a", contents + add_on, contents + "0100000000000001/romfs/b")).equals("My mod")
            && Files.exists(added) && Files.exists(romfs.resolve("a")) && !Files.exists(romfs.resolve("b")), "one for the game and its add-on content");
        check(unzip(data, "a.zip", zip("Red/romfs/a", "Red/" + add_on, "Blue/01009BF0072D5002/romfs/b")).equals("Red")
            && Files.exists(added) && Files.exists(romfs.resolve("a")) && !Files.exists(data.resolve("mod.importing/01009BF0072D5002")), "another mod's add-on part stays out");
        check(unzip(data, null, zip("romfs/romfs/a")).isEmpty() && Files.exists(romfs.resolve("romfs/a")), "a zip without a name");
        check(unzip(data, "a.zip", zip("romfs/../../../evil")).startsWith("! This file holds no mod") && !Files.exists(data.resolve("evil")), "no file outside the mod");
        check(unzip(data, "a.zip", zip("Hat/ObjectData/a.szs")).startsWith("! This file holds no mod"), "no romfs, no mod");
        check(unzip(data, "a.7z", new byte[] {'7', 'z', 0, 1, 2, 3}).startsWith("! This file holds no mod"), "not a zip");
        byte[] whole = zip("romfs/a", "romfs/some longer name to cut");
        check(unzip(data, "a.zip", java.util.Arrays.copyOf(whole, whole.length / 3)).startsWith("! The zip file can't be read"), "a download cut short");
        int second = 4;
        while (!(whole[second] == 'P' && whole[second + 1] == 'K' && whole[second + 2] == 3)) ++second;
        check(unzip(data, "a.zip", java.util.Arrays.copyOf(whole, second)).startsWith("! The zip file can't be read"), "one cut just between two files");
        check(unzip(data, "a.zip", whole).equals("a"), "the whole one");
        GameFiles.clear(data);
    }

    // A copy of the game that was cut off: what the next one takes as it is, and what it reads again.
    private static void copies(Path marks, Path into) throws java.io.IOException {
        Files.writeString(into.resolve("older"), "12345");
        CopyMarks first = new CopyMarks(marks, "content://a", into);
        check(!first.goesOn() && CopyMarks.from(marks, into) == null, "no copy begun");
        check(!first.begun() && Files.exists(into.resolve("older")), "a folder that holds no game costs nothing");
        first.begin();
        check(!Files.exists(into.resolve("older")), "a new copy begins empty");
        for (String file : List.of("main", "sdk", "late")) Files.writeString(into.resolve(file), "12345");
        first.add("main", 5, 100);
        first.add("sdk", 5, 100);
        first.finish();
        first.add("late", 5, 100);  // (the app ends before it is written down)
        CopyMarks same = new CopyMarks(marks, "content://a", into);
        check(same.goesOn() && !same.begun() && "content://a".equals(CopyMarks.from(marks, into)), "the same folder goes on");
        check(same.has("main", 5, 100) && !same.has("late", 5, 100), "only what is known to be whole");
        check(!same.has("main", 6, 100) && !same.has("main", 5, 101) && !same.has("main", -1, 100), "a file changed since is read again");
        Files.writeString(into.resolve("sdk"), "123");
        check(!same.has("sdk", 5, 100), "a file cut short is read again");
        Files.writeString(marks, Files.readString(marks) + "5\t100\tla");
        same = new CopyMarks(marks, "content://a", into);
        same.begin();
        same.add("late", 5, 100);
        same.finish();
        same = new CopyMarks(marks, "content://a", into);
        check(same.has("main", 5, 100) && same.has("late", 5, 100) && !same.has("la", 5, 100), "a line cut short spoils no other");
        check(!new CopyMarks(marks, "content://b", into).goesOn(), "another folder begins anew");
        same.discard();
        check(CopyMarks.from(marks, into) == null, "a copy done with is forgotten");
    }

    public static void main(String[] args) throws Exception {
        final long gb = 1L << 30;
        check(Room.problem("the copy", 7 * gb, 8 * gb) == null && Room.problem("the copy", 7 * gb, 7 * gb) == null, "room enough");
        check(Room.atOnce(8, 0) == 8 && Room.atOnce(8, 2) == 8 && Room.atOnce(8, 3) == 4 && Room.atOnce(8, 4) == 1 && Room.atOnce(8, 5) == 0 && Room.atOnce(1, 3) == 1,
            "a hot phone compiles fewer files at once");
        check(Room.problem("the copy", 7 * gb, 0) == null && Room.problem("the copy", 0, gb) == null, "not known: not refused");
        String problem = Room.problem("the copy", 7 * gb, 5 * gb);
        check(problem.contains("5120 MB free") && problem.contains("the copy needs 7168 MB"), "too little: " + problem);
        check(Room.full(new IOException("x", new IOException("write failed: ENOSPC (No space left on device)"))), "a full device, as a cause");
        check(!Room.full(new IOException("Cannot open a file")) && !Room.full(new IOException()), "another failure");
        check(Room.explain(new IOException("Cannot open a file.")).equals("Cannot open a file."), "a failure in its own words");
        check(Room.explain(new IllegalStateException("x")).contains("IllegalStateException"), "an unexpected one by its name");
        String gone = "What you chose can't be read any more.";
        check(Room.source(new SecurityException("x")).getMessage().startsWith(gone) && Room.source(new java.io.FileNotFoundException("No root for 1A2B-3C4D")).getMessage().startsWith(gone)
            && Room.source(new IOException("read failed: EIO (I/O error)")).getMessage().startsWith(gone), "a card taken out, in words for a player");
        IOException full = new IOException("write failed: ENOSPC (No space left on device)");
        check(Room.source(full) == full && !Say.in(Room.source(new SecurityException()).getMessage(), "de").startsWith("What"), "another failure as it is");
        check(Room.killed(137) && !Room.killed(1) && !Room.killed(139), "Android's kill");
        check(!Room.fits(300, 299, 0, 1) && Room.fits(300, 300, 0, 1) && !Room.fits(300, 500, 201, 2), "what the memory holds");
        check(Room.fits(300, -5, 900, 0), "one at the least");
        check(Room.compilerMemory(10L << 20) > 278L << 20 && Room.compilerMemory(1L << 20) > 125L << 20, "more than was measured");
        check(new Room.Pace(100).minutesLeft(10, 60) == 9 && new Room.Pace(100).minutesLeft(10, 10) == -1
            && new Room.Pace(100).minutesLeft(1, 600) == -1 && new Room.Pace(100).minutesLeft(99, 600) == 1, "the time left, once it can be told");
        // Half as fast for the first ten minutes (the shaders beside it), then a hot phone at a quarter.
        Room.Pace pace = new Room.Pace(100000);
        for (int s = 10; s <= 600; s += 10) pace.minutesLeft(s * 25, s);
        int after = 0;
        for (int s = 610; s <= 900; s += 10) after = pace.minutesLeft(15000 + (s - 600) * 50, s);
        check(after == 23, "by the last minutes, not by the slow start: " + after);
        for (int s = 910; s <= 1200; s += 10) after = pace.minutesLeft(30000 + (s - 900) * 12, s);
        check(after == 92, "and slower again: " + after);
        check(Room.compiling(3, 9, -1, 0).equals("Compiling 3 of 9 files…") && Room.compiling(3, 9, 4, 2).equals("Compiling 3 of 9 files, about 4 min left…"), "how far it is");
        for (int heat = 3; heat <= 6; ++heat)
            for (int minutes = -1; minutes <= 4; minutes += 5) {
                String said = Room.compiling(3, 9, minutes, heat);
                check(said.contains(heat >= 5 ? "too hot" : "is hot") && ToolOutput.part(said) == 33 && !Say.in(said, "de").contains("device")
                    && !Say.in(said, "de").contains("Compiling") && Say.in(said, "ja").contains("9 個中 3 個"), "a hot phone, said: " + said);
            }
        check(Room.outOfMemory("x\nshader_xlate stopped (exit -9): see its output above\n") && Room.outOfMemory("qilin_python ended by signal 9.")
            && !Room.outOfMemory("exit 9"), "a program's program ended by Android");

        Path log = Path.of(args[0] + ".log");
        Files.createDirectories(log.toAbsolutePath().getParent());
        Files.writeString(log, "an earlier build: error: old\n");
        ToolOutput output = new ToolOutput(log);
        check(output.more().isEmpty() && output.text().isEmpty(), "nothing said yet");
        Files.writeString(log, "  emitted 35/140 files (20s)\n  emit", java.nio.file.StandardOpenOption.APPEND);
        check(output.more().equals(List.of("  emitted 35/140 files (20s)")), "only whole lines");
        Files.writeString(log, "ted 70/140 files (30s)\nfatal error: disc\n", java.nio.file.StandardOpenOption.APPEND);
        check(output.more().equals(List.of("  emitted 70/140 files (30s)", "fatal error: disc")), "each once");
        check(ToolOutput.reason(output.text()).equals("fatal error: disc"), "the reason, not an earlier build's");
        check(ToolOutput.reason("{\n \"ok\": false,\n \"message\": \"This \\\"x\\\" isn\\u0027t it.\"\n}\n").equals("This \"x\" isn't it."), "identify's answer");
        check(ToolOutput.reason("Lifting main\nThe lifter stopped on main (exit 1).\n\n").equals("The lifter stopped on main (exit 1)."), "the last words");
        check(ToolOutput.reason("\n").isEmpty(), "none");
        check(ToolOutput.percent("  emitted 35/140 files (20s)") == 25 && ToolOutput.percent("  500/7000  12 s") == 7
            && ToolOutput.percent("RomFS: 45% (1 of 2 MB)") == 45 && ToolOutput.percent("analysis: 42860 functions") == -1
            && ToolOutput.percent("  9/0 files") == -1, "how far a program is");
        check(output.progress("main: emitted 60/120 files (9s)") == 32 && output.progress("sdk: emitted 66/66 files (9s)") == 67
            && output.progress("sdk: analysis: 34990 functions") == -1 && output.progress("main: emitted 120/120 files (20s)") == 100
            && output.progress("  500/7000  12 s") == 7, "two modules at once, one step");
        check(new ToolOutput(log).progress("main: lifted already from the same module by the same lifter (0.3s)") == 65, "a module left as it was");
        check(Room.shadersBeside(8, 2L << 30, 0) && !Room.shadersBeside(8, 1L << 30, 0) && !Room.shadersBeside(2, 8L << 30, 0) && !Room.shadersBeside(8, 4L << 30, 3)
            && Room.shaderThreads(8) == 4 && Room.shaderThreads(6) == 3 && Room.shaderThreads(1) == 1, "shaders beside the compilers");
        check(ToolOutput.part("Compiling 65 of 260 files, about 9 min left…") == 25 && ToolOutput.part("Translating the game's shaders: 45%…") == 45
            && ToolOutput.part("Preparing your game… 3 MB copied") == -1 && ToolOutput.part("Stopping…") == -1 && ToolOutput.part(null) == -1, "for the bar");
        check(Say.in("Ready to build on this device. The last full build took about 14 min", "de").equals("Bereit zum Erstellen auf diesem Gerät. Die letzte vollständige Erstellung dauerte etwa 14 Min."), "how long it took here");
        check(Say.in("Compiling 65 of 260 files, about 9 min left…", "de").equals("Datei 65 von 260 wird kompiliert, noch etwa 9 Min.…")
            && Say.in("Compiling 65 of 260 files…", "de").equals("Datei 65 von 260 wird kompiliert…"), "with the time left and without");
        check(Say.in("Game recompiler failed: x", "es").equals("Recompilador del juego falló: x"), "a failure with its reason");
        check(Say.in("Compiling a.cpp failed (1). See the build log.", "de").equals("Kompilierung von a.cpp ist fehlgeschlagen (1). Näheres steht im Protokoll.")
            && Say.in("Compiling 3 of 5 files…", "de").contains("3 von 5"), "a file that didn't compile, and the progress");
        for (String[] of : new String[][] {{"de", "Verlasse zuerst das Spiel, um die Mods zu ändern."}, {"nl", "Sluit eerst het spel om dit te doen: de mods aanpassen."},
                                           {"pt", "Saia do jogo primeiro para mudar os mods."}})
            check(Say.in("Leave the game first, then change the mods.", of[0]).equals(of[1]), "a sentence in a sentence: " + of[0]);

        check(VulkanSupport.enough(0x00403000) && !VulkanSupport.enough(0x00402000) && !VulkanSupport.enough(0), "Vulkan 1.3 is needed");
        check(VulkanSupport.status(0x00401000).equals("This device has Vulkan 1.1. The game needs Vulkan 1.3."), "and said");

        check(PhoneCpu.flags("processor\t: 0\nvendor_id\t: GenuineIntel\nflags\t\t: fpu aes\n").isEmpty(), "an x86 emulator: nothing");
        check(PhoneCpu.flags("processor\t: 0\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid lrcpc sve\n"
            + "CPU part\t: 0xd46\n").equals(List.of("-march=armv8-a+crc+lse+rcpc+aes+sha2")), "a recent phone, without SVE");
        check(PhoneCpu.flags("Features\t: fp asimd crc32 atomics\n\nFeatures\t: fp asimd crc32\n").equals(List.of("-march=armv8-a+crc")),
            "only what every core has");
        check(PhoneCpu.flags("Features\t: fp asimd aes sha2\n").equals(List.of("-march=armv8-a")), "half a pair isn't enough");

        check(Say.in("Play", "en").equals("Play") && Say.in("Play", "ja").equals("遊ぶ") && Say.in("Play", "fi").equals("Play") && Say.in("Play", "de").equals("Spielen"), "a text");
        check(Say.in(Room.problem("the build", 12L << 30, 4L << 30), "de").equals("Auf diesem Gerät sind 4096 MB frei; das Erstellen braucht "
            + "12288 MB. Gib Speicher frei und versuche es noch einmal."), "one with what changes in it");
        check(Say.in(VulkanSupport.status(0x00401000), "fr").equals("Cet appareil : Vulkan 1.1. Le jeu demande Vulkan 1.3."), "a part that stays");
        check(Say.in("Preparing your game… 3 of 5 MB copied", "es").equals("Preparando el juego… 3 de 5 MB copiados")
            && Say.in("Preparing your game… 3 MB copied", "es").equals("Preparando el juego… 3 MB copiados"), "the closer of two");
        check(Say.code(java.util.Locale.forLanguageTag("zh-TW")).equals("zh-Hant") && Say.code(java.util.Locale.forLanguageTag("zh-Hans-HK")).equals("zh")
            && Say.code(java.util.Locale.forLanguageTag("pt-BR")).equals("pt"), "Chinese by its script, or where it is written");
        check(Say.in("Something rare.", "it").equals("Something rare.") && Say.in(null, "it") == null, "an unknown one stays");
        for (String[] row : Say.TEXTS) {
            check(row.length == 12, "every language: " + row[0]);
            for (String text : row)
                for (int i = 0; i < 4; ++i) check(text.contains("{" + i + "}") == row[0].contains("{" + i + "}"), "the places of: " + text);
        }

        check(!ObjectCache.key(List.of("ab", "c")).equals(ObjectCache.key(List.of("a", "bc"))), "two lists, two keys");
        Path folder = Path.of(args[0]);
        Files.createDirectories(folder);
        Path data = folder.resolve("data");
        check(GameFiles.mods(data).isEmpty() && GameFiles.screenshots(data).isEmpty(), "a game that hasn't run yet");
        for (String text : new String[] {"old", "new"}) {
            Path staged = GameFiles.stageMod(data);
            Files.createDirectories(staged.resolve("romfs/SubActor"));
            Files.writeString(staged.resolve("romfs/SubActor/" + text), text);
            check(GameFiles.putMod(data, staged, "My colours").equals("My colours"), "a mod put in place");
        }
        check(GameFiles.mods(data).equals(List.of("My colours")) && !Files.exists(data.resolve("mod.importing"))
            && Files.exists(data.resolve("mods/My colours/romfs/SubActor/new")) && !Files.exists(data.resolve("mods/My colours/romfs/SubActor/old")),
            "a newer version takes the older one's place, whole");
        Files.createDirectories(data.resolve("mod.replaced"));
        Files.move(data.resolve("mods/My colours"), data.resolve("mod.replaced/My colours"));
        GameFiles.stageMod(data);
        check(GameFiles.mods(data).equals(List.of("My colours")) && !Files.exists(data.resolve("mod.replaced")), "a mod out of its place when the app ended");
        GameFiles.clear(data.resolve("mod.importing"));
        try {
            GameFiles.putMod(data, data.resolve("mod.gone"), "My colours");
            check(false, "a mod that isn't there was put in place");
        } catch (java.io.IOException e) {
            check(Files.exists(data.resolve("mods/My colours/romfs/SubActor/new")), "the mod it would have replaced is still there");
        }
        check(GameFiles.freeName(data).equals("Mod"), "a mod without a name");
        Files.createDirectories(data.resolve("mods/Mod"));
        Files.createDirectories(data.resolve("mods/Mod 2.off"));
        check(GameFiles.freeName(data).equals("Mod 3"), "another doesn't take its place");
        GameFiles.clear(data.resolve("mods/Mod"));
        GameFiles.clear(data.resolve("mods/Mod 2.off"));
        String called = "";
        for (String on : new String[] {"Blue hat", "atmosphere", "contents", "01009BF0072D4000", "romfs"}) called = GameFiles.modName(on, called);
        check(called.equals("Blue hat") && GameFiles.modName(null, "").isEmpty() && GameFiles.modName("contents", "").isEmpty(),
            "a mod packed for the console has the name of the folder around it");
        unzip(folder.resolve("zips"));
        GameFiles.removeMod(data, "../mods");
        check(GameFiles.mods(data).size() == 1, "only a mod is removed");
        GameFiles.removeMod(data, "My colours");
        check(GameFiles.mods(data).isEmpty(), "a mod removed");
        check(GameFiles.folderName("a/b").equals("a b") && GameFiles.folderName(null).equals("Mod") && GameFiles.folderName("..").equals("Mod")
            && GameFiles.folderName("Hat.off").equals("Hat") && GameFiles.folderName(".hidden").equals("hidden")
            && GameFiles.folderName("a.off .").equals("a") && GameFiles.folderName(". .x").equals("x"), "a mod's folder name");
        Path objects = folder.resolve("objects"), made = folder.resolve("chunk-0.o");
        String key = ObjectCache.key(List.of("source", "flags")), other = ObjectCache.key(List.of("other"));
        ObjectCache first = new ObjectCache(objects);
        check(first.find(key) == null, "nothing kept yet");
        Files.writeString(made, "compiled");
        Path kept = first.keep(key, made);
        check(!Files.exists(made) && Files.readString(kept).equals("compiled"), "kept");
        Files.writeString(made, "another");
        first.keep(other, made);
        ObjectCache second = new ObjectCache(objects);
        check(kept.equals(second.find(key)), "found by the next build");
        second.trim();
        check(second.find(key) != null && second.find(other) == null, "what a whole build didn't use goes");
        Files.writeString(kept, "comp");
        check(new ObjectCache(objects).find(key) == null, "one cut short is compiled again");
        copies(folder.resolve("copied"), Files.createDirectories(folder.resolve("disc.importing")));
        System.out.println("LauncherRulesTest: ok");
    }
}
