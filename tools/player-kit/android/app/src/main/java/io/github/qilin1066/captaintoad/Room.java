package io.github.qilin1066.captaintoad;

import java.io.IOException;

// The space a copy or a build needs, in words the player can act on (tested on a desktop JVM: LauncherRulesTest).
final class Room {
    // The build's own needs: its compiler unpacked, the game's code (some 310 MB of C++), what is compiled from it and the shaders.
    static final long BUILD = 2048L << 20;

    private Room() {}

    // Whether there is room for `size` bytes with `free` usable (either -1 or 0: not known, so not refused).
    static String problem(String what, long size, long free) {
        if (size <= 0 || free <= 0 || size <= free) return null;
        return "This device has " + (free >> 20) + " MB free, and " + what + " needs " + (size >> 20)
            + " MB. Free some space, then try again.";
    }

    // Whether `e` (or what caused it) is the storage being full: ENOSPC, or a quota's EDQUOT.
    static boolean full(Throwable e) {
        for (int depth = 0; e != null && depth < 8; e = e.getCause(), ++depth) {
            String text = String.valueOf(e.getMessage());
            if (text.contains("ENOSPC") || text.contains("No space left") || text.contains("EDQUOT") || text.contains("quota exceeded"))
                return true;
        }
        return false;
    }

    // What to say of a copy or build that failed.
    static String explain(Exception e) {
        if (full(e)) return "The device ran out of space. Free some, then try again: what is already compiled is kept.";
        String message = e.getMessage();
        return e instanceof IOException && message != null && !message.isEmpty() ? message : e.toString();
    }

    // A copy that failed, `e`, in words for a player where what is copied from has gone: an SD card or a drive taken out, or
    // the app it is in no longer lets this one read it. Android says that with an exception's name or "No root for 1A2B-3C4D".
    static IOException source(Exception e) {
        String text = String.valueOf(e.getMessage());
        if (e instanceof SecurityException || e instanceof IllegalArgumentException || e instanceof java.io.FileNotFoundException
            || e instanceof IOException && (text.contains("EIO") || text.contains("ENODEV") || text.contains("ENOTCONN") || text.contains("ENXIO")))
            return new IOException("What you chose can't be read any more. If it is on an SD card or a USB drive, put that back in, then choose it again.", e);
        if (e instanceof RuntimeException) throw (RuntimeException) e;
        return (IOException) e;
    }

    // Whether a tool's exit code is Android ending it (SIGKILL): memory ran short.
    static boolean killed(int code) { return code == 128 + 9; }

    // Or whether it says so itself, of its own memory or of a program it ran in turn (qilin runs the lifter's Python and
    // the shader translator).
    static boolean outOfMemory(String said) {
        return said.contains("ended by signal 9") || said.contains("(exit -9)") || said.contains("MemoryError") || said.contains("ut of memory")
            || said.contains("OutOfMemoryException") || said.contains("std::bad_alloc") || said.contains("Cannot allocate memory");
    }

    // What the compiler of a file of `source` bytes takes at its most. Measured with this compiler on the game's own
    // code: 60 to 125 MB for a file of 1.2 MB, 174 and 278 MB for the two tables of 7 and 10 MB. (One figure for all of
    // them, 600 MB, left most of a phone's cores without work.)
    static long compilerMemory(long source) { return (120L << 20) + 32 * source; }

    // Whether one more compiler may start: none is running, or what it takes fits in the memory Android can still give
    // before it starts closing apps (this one among them), less what the ones started just now have yet to take.
    static boolean fits(long need, long available, long promised, int running) { return running == 0 || need <= available - promised; }

    // How many compilers may run at once on a phone that is hot (PowerManager's thermal status: 3 severe, 4 critical, from 5
    // on it is about to switch itself off: none is started until it has cooled down). Android itself only slows the cores
    // down, all of them, and the game's heat stays in the case for the whole build.
    static int atOnce(int cores, int heat) {
        return heat >= 5 ? 0 : heat == 4 ? 1 : heat == 3 ? Math.max(1, cores / 2) : Math.max(1, cores);
    }

    // What the player is told of the compiling: how far it is, how long it still takes (below 0: not known yet), and why
    // it goes slower.
    static String compiling(int done, int all, int minutes, int heat) {
        String text = "Compiling " + done + " of " + all + " files";
        if (heat >= 5) return text + ". The device is too hot: the build goes on once it has cooled down…";
        if (minutes >= 0) text += ", about " + minutes + " min left";
        return text + (heat >= 3 ? ". The device is hot: slower until it has cooled down…" : "…");
    }

    // Whether the shaders are translated while the first files are compiled: with half the cores each. Otherwise, one
    // after the other, on a hot phone too. (2 GB: the translator takes some hundred MB for the 500 shaders of a start.)
    static boolean shadersBeside(int cores, long available, int heat) { return cores >= 4 && available >= 2L << 30 && heat < 3; }

    // Or already while the lifter is at work, which itself takes up to 2 GB for its two parts and their workers, by what
    // is free as it starts.
    static boolean shadersBesideLift(long available) { return available >= 4L << 30; }

    // The threads the translator takes (qilin shaders).
    static int shaderThreads(int cores) { return Math.max(1, Math.min(cores / 2, 4)); }

    // The minutes a build has still to go, by the bytes compiled in its last minutes: at the start the shaders' translator
    // takes half the cores, and a phone that gets hot slows down, so the whole of it said too much or too little.
    static final class Pace {
        private static final long WINDOW = 180;  // seconds
        private final java.util.ArrayDeque<long[]> marks = new java.util.ArrayDeque<>();
        private final long all;

        Pace(long all) {
            this.all = all;
            marks.add(new long[] { 0, 0 });
        }

        // After `seconds`, `done` of all bytes are compiled; -1 while that says little.
        int minutesLeft(long done, long seconds) {
            marks.add(new long[] { seconds, done });
            while (marks.size() > 2) {  // (the first is the last one outside the window)
                long[] first = marks.poll();
                if (seconds - marks.peek()[0] >= WINDOW) continue;
                marks.addFirst(first);
                break;
            }
            long[] from = marks.peek();
            long took = seconds - from[0], made = done - from[1];
            if (took < 45 || made <= 0 || done * 50 < all) return -1;
            return (int) Math.max(1, Math.round((double) took * (all - done) / made / 60));
        }
    }
}
