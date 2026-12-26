package io.github.qilin1066.captaintoad;

import android.content.Context;
import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

// One start of the app, for tools/tests/android_build_test.py, which ends it in the middle and starts it again:
//   build [status]   builds the game; ends itself when that status is shown
//   remove           removes the game
//   import [n]       copies a game of six files; ends itself in the middle of the n-th that is read
final class BuildCutTest {
    static final List<String> FILES = List.of("exefs/main", "exefs/sdk", "romfs/a", "romfs/b", "romfs/c/d", "romfs/c/e");

    static String text(String file) { return (file + " ").repeat(1000); }

    public static void main(String[] args) throws Exception {
        Context app = new Context(new File(args[0]));
        String until = args.length > 2 ? args[2] : "";
        System.out.println("before: ready " + DeviceBuild.ready(app) + ", begun " + DeviceBuild.begun(app) + ", updated " + DeviceBuild.updated(app));
        if (args[1].equals("build")) {
            try {
                DeviceBuild.build(app, status -> {
                    if (!until.isEmpty() && status.startsWith(until)) Runtime.getRuntime().halt(9);
                    if (status.contains("hot")) System.out.println(status);
                });
            } catch (java.io.IOException e) {
                System.out.println("failed: " + e.getMessage());
            }
        } else if (args[1].equals("remove")) {
            try {
                DeviceBuild.remove(app, new File(app.getFilesDir(), "disc"), true);
            } catch (java.io.IOException e) {
                System.out.println("failed: " + e);
            }
        } else {
            File place = new File(app.getFilesDir(), "disc");
            System.out.println("copy: " + DeviceBuild.copyBegun(app, place));
            int[] read = { 0 };
            DeviceBuild.importImage(app, place, "content://games/toad", (into, marks) -> {
                marks.begin();
                for (String file : FILES) {
                    byte[] bytes = text(file).getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    if (marks.has(file, bytes.length, 7)) continue;
                    Path to = into.toPath().resolve(file);
                    Files.createDirectories(to.getParent());
                    boolean last = String.valueOf(++read[0]).equals(until);
                    Files.write(to, last ? java.util.Arrays.copyOf(bytes, 100) : bytes);
                    if (last) Runtime.getRuntime().halt(9);
                    marks.add(file, bytes.length, 7);
                    if (file.equals("romfs/a")) for (int i = 0; i < 500; ++i) marks.add(file, bytes.length, 7);  // (as many as are written down at once)
                }
                marks.finish();
            });
            System.out.println("read: " + read[0]);
            File copied = LauncherActivity.gameFolder(app);
            for (String file : FILES)
                if (!new String(Files.readAllBytes(copied.toPath().resolve(file)), java.nio.charset.StandardCharsets.UTF_8).equals(text(file)))
                    throw new AssertionError(file);
        }
        System.out.println("after: ready " + DeviceBuild.ready(app) + ", begun " + DeviceBuild.begun(app) + ", updated " + DeviceBuild.updated(app));
    }
}
