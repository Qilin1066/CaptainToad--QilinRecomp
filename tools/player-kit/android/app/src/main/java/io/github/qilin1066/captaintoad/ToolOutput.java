package io.github.qilin1066.captaintoad;

import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

// What a program of the build writes to the log while it runs: its progress, and in the end why it failed, which was a
// number and "See the build log" for a player who then had to save a file and read it. Plain Java, no Android classes:
// tools/tests/android/LauncherRulesTest.java runs it on a desktop JVM.
final class ToolOutput {
    private static final int LARGEST = 1 << 20;   // looked through for the reason: the end of a longer output
    private final Path log;
    private final long from;
    private long read;

    // From the log's end on: made just before the program starts.
    ToolOutput(Path log) {
        this.log = log;
        long size = 0;
        try {
            size = Files.size(log);
        } catch (IOException none) {
            // (no log yet)
        }
        from = read = size;
    }

    private byte[] bytes(long at, int most) {
        try (RandomAccessFile file = new RandomAccessFile(log.toFile(), "r")) {
            long size = file.length();
            if (at >= size) return new byte[0];
            byte[] found = new byte[(int) Math.min(size - at, most)];
            file.seek(at);
            file.readFully(found);
            return found;
        } catch (IOException e) {
            return new byte[0];
        }
    }

    // The whole lines written since the last call.
    List<String> more() {
        byte[] found = bytes(read, LARGEST);
        int end = found.length;
        while (end > 0 && found[end - 1] != '\n') --end;
        if (end == 0 && found.length == LARGEST) end = LARGEST;  // (a line without an end)
        read += end;
        List<String> lines = new ArrayList<>();
        if (end > 0) for (String line : new String(found, 0, end, StandardCharsets.UTF_8).split("\r?\n")) lines.add(line);
        return lines;
    }

    // All of it, or the end of a long one.
    String text() {
        long size = from;
        try {
            size = Files.size(log);
        } catch (IOException none) {
            // (nothing to say)
        }
        return new String(bytes(Math.max(from, size - LARGEST), LARGEST), StandardCharsets.UTF_8);
    }

    private static final Pattern MESSAGE = Pattern.compile("\"message\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"");
    private static final Pattern ERROR = Pattern.compile("(?:^|[\\s:])(?:fatal )?error: .*|^\\w*(?:Error|Exception): .*", Pattern.CASE_INSENSITIVE);

    // Why the program that said this failed, for the player: the message of `qilin identify`, else the first line that
    // names an error, else its last words; "" for one that said nothing.
    static String reason(String said) {
        Matcher message = MESSAGE.matcher(said);
        if (message.find()) return unescape(message.group(1));
        String last = "";
        for (String line : said.split("\r?\n")) {
            String words = line.trim();
            if (words.isEmpty()) continue;
            if (ERROR.matcher(words).find()) return cut(words);
            last = words;
        }
        return cut(last);
    }

    private static String cut(String line) { return line.length() <= 400 ? line : line.substring(0, 400) + "…"; }

    private static String unescape(String json) {
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < json.length(); ++i) {
            char c = json.charAt(i);
            if (c != '\\' || i + 1 == json.length()) {
                text.append(c);
                continue;
            }
            c = json.charAt(++i);
            if (c == 'u' && i + 4 < json.length()) {
                try {
                    text.append((char) Integer.parseInt(json.substring(i + 1, i + 5), 16));
                    i += 4;
                    continue;
                } catch (NumberFormatException e) {
                    // (not a code: as it stands)
                }
            }
            text.append(c == 'n' ? '\n' : c == 't' ? '\t' : c);
        }
        return text.toString();
    }

    private static final Pattern FILES = Pattern.compile("^\\s*(?:emitted )?(\\d+)/(\\d+)\\b.*");
    private static final Pattern COPIED = Pattern.compile("^.*: (\\d+)% \\(.*");

    private static final Pattern MODULE = Pattern.compile("^(main|sdk): (.*)");
    private final int[] lifted = { 0, 0 };  // how far the game's own code and Nintendo's library are

    // How far the program is, by its next line. The lifter's two modules are one step (the library is the smaller, and
    // they may be at work at the same time): each of its lines says which it is about.
    int progress(String line) {
        Matcher module = MODULE.matcher(line);
        if (!module.matches()) return percent(line);
        int part = module.group(2).startsWith("lifted already") ? 100 : percent(module.group(2));
        if (part < 0) return -1;
        lifted[module.group(1).equals("main") ? 0 : 1] = part;
        return (lifted[0] * 65 + lifted[1] * 35) / 100;
    }

    // How far a step is, in hundredths, by a line of the lifter's ("  emitted 35/143 files (20s)"), the shader
    // translator's ("  500/7223  12 s") or the extraction's ("RomFS: 45% (...)"); -1 for any other line.
    static int percent(String line) {
        Matcher files = FILES.matcher(line);
        if (files.matches()) {
            try {
                long done = Long.parseLong(files.group(1)), all = Long.parseLong(files.group(2));
                return all <= 0 || done > all ? -1 : (int) (done * 100 / all);
            } catch (NumberFormatException e) {
                return -1;
            }
        }
        Matcher copied = COPIED.matcher(line);
        return copied.matches() && copied.group(1).length() <= 3 ? Math.min(Integer.parseInt(copied.group(1)), 100) : -1;
    }

    private static final Pattern PART = Pattern.compile("^.*?(\\d+) of (\\d+)\\b.*|^.*?(\\d+)%.*", Pattern.DOTALL);

    // The same by what the app says of its work ("Compiling 35 of 260 files…", "…3 of 5 MB copied", "…: 45%…"), for the
    // bar beside it; -1 where it names no part.
    static int part(String status) {
        Matcher m = PART.matcher(status == null ? "" : status);
        if (!m.matches()) return -1;
        try {
            if (m.group(3) != null) return Math.min(Integer.parseInt(m.group(3)), 100);
            long done = Long.parseLong(m.group(1)), all = Long.parseLong(m.group(2));
            return all <= 0 || done > all ? -1 : (int) (done * 100 / all);
        } catch (NumberFormatException e) {
            return -1;
        }
    }
}
