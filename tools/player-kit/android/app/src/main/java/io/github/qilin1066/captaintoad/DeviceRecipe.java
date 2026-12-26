package io.github.qilin1066.captaintoad;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.function.Consumer;

final class DeviceRecipe {
    private DeviceRecipe() {}

    static File input(Context context) { return LauncherActivity.gameFolder(context); }
    static File identityFile(Context context) { return new File(input(context), "exefs/main"); }
    static List<String> compilerFlags() {
        List<String> flags = new ArrayList<>(List.of("-fno-strict-aliasing", "-fno-finite-loops", "-fomit-frame-pointer",
            "-fvisibility=hidden"));
        flags.addAll(PhoneCpu.flags());
        return flags;
    }

    static void checkDisc(Context context, Path work, File disc) throws IOException, InterruptedException {
        try {
            DeviceBuild.run(context, work, "Game check", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
                "identify", disc.getPath(), "--json", "--build", "Captain Toad: Treasure Tracker 1.3.0"));
        } catch (DeviceBuild.ToolException e) {
            // Its answer is written for the player: which file or version is missing. (That this download is for 1.3.0,
            // which it adds, the app says already.)
            int end = e.reason.indexOf(" This download is for ");
            throw e.reason.isEmpty() ? e : new IOException(end < 0 ? e.reason : e.reason.substring(0, end), e);
        }
    }

    // The game's files laid out for the steps below.
    static void prepare(Context context, File disc, Path stage) throws IOException, InterruptedException {
        DeviceBuild.run(context, stage, "Game preparation", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(), "extract",
            disc.getPath(), "--out", DeviceBuild.gameDirectory(context).toString()));
    }

    static void generate(Context context, Path kit, Path stage, Path output, Consumer<String> progress)
            throws IOException, InterruptedException {
        DeviceBuild.runAgain(context, stage, "Game recompiler", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(), "lift",
            DeviceBuild.gameDirectory(context).toString(), output.toString(), "--kit", kit.toString()),
            percent -> progress.accept("Recompiling the game's code: " + percent + "%…"));
    }

    static void shaders(Context context, Path kit, Path stage, Consumer<String> progress) throws IOException, InterruptedException {
        progress.accept("Translating the game's shaders…");
        DeviceBuild.runAgain(context, stage, "Shader translator", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(), "shaders",
            DeviceBuild.gameDirectory(context).toString(), "--kit", kit.toString()),
            percent -> progress.accept("Translating the game's shaders: " + percent + "%…"));
    }
}
