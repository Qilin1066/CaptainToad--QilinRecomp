package io.github.qilin1066.captaintoad;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

// Which files of the game a copy has already, so that one that was cut off (the app or the phone ended, a drive pulled out,
// the connection lost) goes on from there. The first line is the folder it is from, then a line for each file: its size,
// when it was changed, and its place. A file is named only once it is on the storage itself, so that a battery that ends
// leaves none that is named and empty. Plain Java, no Android classes: tools/tests/android/LauncherRulesTest.java runs it.
final class CopyMarks {
    private static final String HEAD = "qilin copy 1\t";
    private static final long OFTEN = 64L << 20;  // bytes copied between two looks at the storage

    private final Path file, folder;
    private final String from;
    private final Map<String, String> done = new HashMap<>();   // place -> size and time
    private final List<String> waiting = new ArrayList<>();     // places copied since, and their lines
    private final List<String> lines = new ArrayList<>();
    private long copied;
    private boolean goesOn, begun, unfinished;

    CopyMarks(Path file, String from, Path folder) throws IOException {
        this.file = file;
        this.folder = folder;
        this.from = from.replaceAll("[\\t\\r\\n]", " ");
        if (!this.from.equals(from(file, folder))) return;
        goesOn = true;
        String text = read(file);
        // (The last line may be cut short.)
        String[] all = text.substring(0, text.lastIndexOf('\n') + 1).split("\n");
        for (int i = 1; i < all.length; ++i) {
            String[] parts = all[i].split("\t", 3);
            if (parts.length == 3) done.put(parts[2], parts[0] + "\t" + parts[1]);
        }
    }

    private static String read(Path file) throws IOException { return new String(Files.readAllBytes(file), StandardCharsets.UTF_8); }

    // The folder that the copy begun in `folder` is from, or null: there is none.
    static String from(Path file, Path folder) {
        try {
            if (!Files.isDirectory(folder)) return null;
            String text = read(file);
            int end = text.indexOf('\n');
            return end > HEAD.length() && text.startsWith(HEAD) ? text.substring(HEAD.length(), end) : null;
        } catch (IOException e) {
            return null;
        }
    }

    boolean goesOn() { return goesOn; }
    // Whether the folder is this copy's: until then it holds what an earlier one brought, which a folder chosen by mistake
    // must not cost the player.
    boolean begun() { return begun; }
    // Whether the copy itself, not what comes after it, is what an error ended.
    boolean unfinished() { return unfinished; }

    void begin() throws IOException {
        if (!goesOn) {
            Files.deleteIfExists(file);
            GameFiles.clear(folder);
            Files.createDirectories(folder);
            append(HEAD + from + "\n");
        }
        begun = unfinished = true;
    }

    // Whether the file is there already, as the chosen folder has it now. (One whose size its app doesn't say is copied again.)
    boolean has(String place, long size, long changed) throws IOException {
        Path copy = folder.resolve(place);
        return size > 0 && (size + "\t" + changed).equals(done.get(place)) && Files.isRegularFile(copy) && Files.size(copy) == size;
    }

    // `size` bytes of `place` are copied.
    void add(String place, long size, long changed) throws IOException {
        if (place.indexOf('\n') < 0 && place.indexOf('\r') < 0) {
            waiting.add(place);
            lines.add(size + "\t" + changed + "\t" + place + "\n");
        }
        copied += size;
        if (copied >= OFTEN || waiting.size() >= 500) write();
    }

    void finish() throws IOException {
        write();
        unfinished = false;
    }

    void discard() throws IOException {
        Files.deleteIfExists(file);
        goesOn = begun = unfinished = false;
        done.clear();
    }

    private void write() throws IOException {
        for (String place : waiting) {
            try (FileChannel one = FileChannel.open(folder.resolve(place), StandardOpenOption.WRITE)) {
                one.force(true);
            }
        }
        append(String.join("", lines));
        waiting.clear();
        lines.clear();
        copied = 0;
    }

    private void append(String text) throws IOException {
        try (FileChannel out = FileChannel.open(file, StandardOpenOption.CREATE, StandardOpenOption.WRITE)) {
            out.position(out.size());
            // (After a line that was cut short.)
            ByteBuffer bytes = ByteBuffer.wrap(((out.size() > 0 && !read(file).endsWith("\n") ? "\n" : "") + text).getBytes(StandardCharsets.UTF_8));
            while (bytes.hasRemaining()) out.write(bytes);
            out.force(true);
        }
    }
}
