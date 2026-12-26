package io.github.qilin1066.captaintoad;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

// What the game's code may use of this phone's processor. The build runs on the phone it is for, and yet compiled for the
// first ARM64 processors: atomics as loops, checksums and ciphers by tables. Only what the kernel lists for every core counts
// (a processor's name is no word on what the system lets programs use), and never SVE, whose state some phones' systems
// don't keep.
final class PhoneCpu {
    private PhoneCpu() {}

    // The compiler's flags for a /proc/cpuinfo; none where it lists no features (CI's x86 emulator).
    static List<String> flags(String cpuinfo) {
        Set<String> all = null;
        for (String line : cpuinfo.split("\n")) {
            int colon = line.indexOf(':');
            if (colon < 0 || !line.substring(0, colon).trim().equals("Features")) continue;
            Set<String> core = new HashSet<>(Arrays.asList(line.substring(colon + 1).trim().split("\\s+")));
            if (all == null) all = core;
            else all.retainAll(core);
        }
        if (all == null) return List.of();
        StringBuilder march = new StringBuilder("-march=armv8-a");
        if (all.contains("crc32")) march.append("+crc");
        if (all.contains("atomics")) march.append("+lse");
        if (all.contains("lrcpc")) march.append("+rcpc");
        if (all.contains("aes") && all.contains("pmull")) march.append("+aes");
        if (all.contains("sha1") && all.contains("sha2")) march.append("+sha2");
        return List.of(march.toString());
    }

    static List<String> flags() {
        try {
            return flags(new String(Files.readAllBytes(Paths.get("/proc/cpuinfo")), StandardCharsets.UTF_8));
        } catch (java.io.IOException | RuntimeException e) {
            return new ArrayList<>();
        }
    }
}
