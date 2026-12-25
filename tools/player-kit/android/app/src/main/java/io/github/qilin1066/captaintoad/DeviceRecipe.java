package io.github.qilin1066.captaintoad;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.file.Path;
import java.util.List;

final class DeviceRecipe {
    // One compile's (tools/game.conf's COMPILE_MEMORY_MB).
    static final long COMPILE_MEMORY_MB = 600;

    private DeviceRecipe() {}

    static File input(Context context) { return LauncherActivity.gameFolder(context); }
    static File identityFile(Context context) { return new File(input(context), "exefs/main"); }
    static List<String> compilerFlags() { return List.of("-fno-strict-aliasing", "-fvisibility=hidden"); }

    static void checkDisc(Context context, Path work, File disc) throws IOException, InterruptedException {
        DeviceBuild.run(context, work, "Game check", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
            "identify", disc.getPath(), "--json", "--build", "Captain Toad: Treasure Tracker 1.3.0"));
    }

    static void generate(Context context, File disc, Path kit, Path stage, Path output)
            throws IOException, InterruptedException {
        String tool = DeviceBuild.tool(context, "qilin_lift").getPath();
        String game = DeviceBuild.gameDirectory(context).toString();
        DeviceBuild.run(context, stage, "Game preparation", List.of(tool, "extract", disc.getPath(), "--out", game));
        DeviceBuild.run(context, stage, "Game recompiler", List.of(tool, "lift", game, output.toString(), "--kit", kit.toString()));
        DeviceBuild.run(context, stage, "Shader translator", List.of(tool, "shaders", game, "--kit", kit.toString()));
    }
}
