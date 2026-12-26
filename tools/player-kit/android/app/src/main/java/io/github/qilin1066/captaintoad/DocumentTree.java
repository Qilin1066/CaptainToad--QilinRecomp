package io.github.qilin1066.captaintoad;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.SystemClock;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.function.LongConsumer;

final class DocumentTree {
    static final class Entry {
        final String id, name;
        final boolean folder;
        final long size, changed;   // as the provider gives them; -1 when it doesn't say

        Entry(String id, String name, boolean folder, long size, long changed) {
            this.id = id;
            this.name = name;
            this.folder = folder;
            this.size = size;
            this.changed = changed;
        }
    }

    private static final long LISTING = 60_000;  // how long a folder may take to be listed, in milliseconds

    private DocumentTree() {}

    private static void stopIfAsked() throws InterruptedIOException {
        if (Thread.currentThread().isInterrupted()) throw new InterruptedIOException("Stopped.");
    }

    static List<Entry> children(ContentResolver resolver, Uri tree, String parent, boolean ignoreHidden) throws IOException {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parent);
        String[] columns = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE, Document.COLUMN_SIZE,
            Document.COLUMN_LAST_MODIFIED };
        // A folder kept online may be given in part, with a mark that the rest is still being fetched: taken as it
        // was, the game was copied without those files.
        for (long end = SystemClock.elapsedRealtime() + LISTING;;) {
            stopIfAsked();
            try (Cursor cursor = resolver.query(children, columns, null, null, null)) {
                if (cursor == null) throw new java.io.FileNotFoundException("Cannot read the chosen folder.");  // (Room.source)
                Bundle about = cursor.getExtras();
                String error = about == null ? null : about.getString(DocumentsContract.EXTRA_ERROR);
                if (error != null) throw new IOException("The chosen folder can't be read whole: " + error);
                if (about == null || !about.getBoolean(DocumentsContract.EXTRA_LOADING)) return entries(cursor, ignoreHidden);
            }
            if (SystemClock.elapsedRealtime() > end)
                throw new IOException("The app this folder is in is still fetching its list of files. Check your connection, or copy the folder to this device first, then try again.");
            try {
                Thread.sleep(500);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                throw new InterruptedIOException("Stopped.");
            }
        }
    }

    // By the columns' names: some apps give their own columns in their own order, whatever is asked for.
    private static List<Entry> entries(Cursor cursor, boolean ignoreHidden) throws IOException {
        List<Entry> entries = new ArrayList<>();
        Set<String> names = new HashSet<>();
        int idAt = cursor.getColumnIndex(Document.COLUMN_DOCUMENT_ID), nameAt = cursor.getColumnIndex(Document.COLUMN_DISPLAY_NAME),
            mimeAt = cursor.getColumnIndex(Document.COLUMN_MIME_TYPE), sizeAt = cursor.getColumnIndex(Document.COLUMN_SIZE),
            changedAt = cursor.getColumnIndex(Document.COLUMN_LAST_MODIFIED);
        if (idAt < 0 || nameAt < 0 || mimeAt < 0) throw new IOException("The app this folder is in doesn't list its files. Copy the folder to this device first, then choose it there.");
        while (cursor.moveToNext()) {
            String id = cursor.getString(idAt), name = cursor.getString(nameAt), mime = cursor.getString(mimeAt);
            if (ignoreHidden && name != null && name.startsWith(".") && !name.equals(".") && !name.equals("..")) continue;
            if (id == null || id.isEmpty() || mime == null || mime.isEmpty() || name == null || name.isEmpty() ||
                name.equals(".") || name.equals("..") || name.contains("/") || name.contains("\\"))
                throw new IOException("The chosen folder contains an invalid file or directory entry.");
            if (!names.add(name)) throw new IOException("The chosen folder contains duplicate entries named " + name + ".");
            long size = sizeAt < 0 || cursor.isNull(sizeAt) ? -1 : cursor.getLong(sizeAt);
            long changed = changedAt < 0 || cursor.isNull(changedAt) ? -1 : cursor.getLong(changedAt);
            entries.add(new Entry(id, name, Document.MIME_TYPE_DIR.equals(mime), size, changed));
        }
        return entries;
    }

    // Where the extracted game lies in the chosen folder: in it, or in one folder of it (the folder around the extracted
    // one is easily chosen instead). Its parts' names in any case, as some tools write them ("ExeFS").
    static final class Game {
        final Map<String, String> parts = new LinkedHashMap<>();  // exefs, romfs and the add-on content (aoc): their documents
        String unextracted;                                       // a game file found where no extracted game is

        boolean found() { return parts.containsKey("exefs") && parts.containsKey("romfs"); }

        static Game in(List<Entry> entries) {
            Game game = new Game();
            for (Entry entry : entries) {
                String name = entry.name.toLowerCase(Locale.ROOT);
                if (entry.folder && (name.equals("exefs") || name.equals("romfs") || name.equals("aoc"))) game.parts.putIfAbsent(name, entry.id);
                if (!entry.folder && name.matches(".*\\.(nsp|xci|nsz|xcz)") && game.unextracted == null) game.unextracted = entry.name;
            }
            if (game.found()) game.unextracted = null;
            return game;
        }
    }

    private static final int LOOKED_INTO = 32;  // folders of the chosen one: a whole Downloads folder isn't gone through

    static Game game(ContentResolver resolver, Uri tree) throws IOException {
        List<Entry> top = children(resolver, tree, DocumentsContract.getTreeDocumentId(tree), true);
        Game here = Game.in(top);
        if (here.found()) return here;
        int looked = 0;
        for (Entry entry : top) {
            if (!entry.folder || ++looked > LOOKED_INTO) continue;
            Game deeper = Game.in(children(resolver, tree, entry.id, true));
            if (deeper.found()) return deeper;
        }
        return here;
    }

    // The folder's name, or null when its app doesn't say.
    static String name(ContentResolver resolver, Uri tree, String document) {
        try (Cursor cursor = resolver.query(DocumentsContract.buildDocumentUriUsingTree(tree, document),
                 new String[] { Document.COLUMN_DISPLAY_NAME }, null, null, null)) {
            int at = cursor == null ? -1 : cursor.getColumnIndex(Document.COLUMN_DISPLAY_NAME);
            return at >= 0 && cursor.moveToFirst() ? cursor.getString(at) : null;
        }
    }

    // What the files say they hold, in bytes (those that don't say count as nothing).
    static long size(ContentResolver resolver, Uri tree, String parent, boolean ignoreHidden) throws IOException {
        return size(resolver, tree, parent, ignoreHidden, new HashSet<>());
    }

    private static long size(ContentResolver resolver, Uri tree, String parent, boolean ignoreHidden, Set<String> ancestors)
            throws IOException {
        if (!ancestors.add(parent)) throw new IOException("The chosen folder contains a directory loop.");
        long all = 0;
        for (Entry entry : children(resolver, tree, parent, ignoreHidden))
            all += entry.folder ? size(resolver, tree, entry.id, ignoreHidden, ancestors) : Math.max(entry.size, 0);
        ancestors.remove(parent);
        return all;
    }

    static long copy(ContentResolver resolver, Uri tree, String parent, File target, long copied, boolean ignoreHidden,
                     long interval, LongConsumer progress) throws IOException {
        return copy(resolver, tree, parent, target, copied, ignoreHidden, interval, progress, null, null);
    }

    // `marks`: what an earlier copy of the same folder has already isn't read again (null: a copy that starts anew each
    // time). `place`: the target's in the folder they speak of.
    static long copy(ContentResolver resolver, Uri tree, String parent, File target, long copied, boolean ignoreHidden,
                     long interval, LongConsumer progress, CopyMarks marks, String place) throws IOException {
        return copy(resolver, tree, parent, target, copied, ignoreHidden, interval, progress, marks, place, new HashSet<>(), new byte[1024 * 1024]);
    }

    private static long copy(ContentResolver resolver, Uri tree, String parent, File target, long copied, boolean ignoreHidden,
                             long interval, LongConsumer progress, CopyMarks marks, String place, Set<String> ancestors, byte[] buffer)
            throws IOException {
        if (!ancestors.add(parent)) throw new IOException("The chosen folder contains a directory loop.");
        try {
            if (marks == null) Files.createDirectory(target.toPath());
            else Files.createDirectories(target.toPath());
            List<Entry> entries = children(resolver, tree, parent, ignoreHidden);
            if (marks != null) {  // (what an earlier copy brought and the folder no longer has)
                Set<String> names = new HashSet<>();
                for (Entry entry : entries) names.add(entry.name);
                File[] before = target.listFiles();
                if (before != null) for (File one : before) if (!names.contains(one.getName())) GameFiles.clear(one.toPath());
            }
            for (Entry entry : entries) {
                File output = new File(target, entry.name);
                String at = place + "/" + entry.name;
                if (entry.folder) {
                    copied = copy(resolver, tree, entry.id, output, copied, ignoreHidden, interval, progress, marks, at, ancestors, buffer);
                    continue;
                }
                if (marks != null) {
                    if (marks.has(at, entry.size, entry.changed)) {
                        copied += entry.size;
                        continue;
                    }
                    Files.deleteIfExists(output.toPath());  // (cut off part way)
                }
                Uri document = DocumentsContract.buildDocumentUriUsingTree(tree, entry.id);
                try (InputStream input = resolver.openInputStream(document)) {
                    if (input == null) throw new IOException("Cannot open " + entry.name + ".");
                    long written = 0;
                    try (OutputStream stream = Files.newOutputStream(output.toPath(), StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
                        for (int size; (size = input.read(buffer)) != -1;) {
                            stopIfAsked();
                            stream.write(buffer, 0, size);
                            long before = copied / interval;
                            copied += size;
                            written += size;
                            if (copied / interval != before) progress.accept(copied);
                        }
                    }
                    // A cloud provider (Drive, OneDrive) that ends the stream early gave a short file, found only
                    // later as a damaged game: the size it listed is the size that must come.
                    // (A size of 0 with bytes behind it is a provider that doesn't know it.)
                    if (entry.size > 0 && written != entry.size)
                        throw new IOException(entry.name + " came through incomplete (" + written + " of " + entry.size
                            + " bytes): if the folder is in cloud storage, download it to the device first, then choose it again.");
                    if (marks != null) marks.add(at, written, entry.changed);
                }
            }
            return copied;
        } finally {
            ancestors.remove(parent);
        }
    }
}
