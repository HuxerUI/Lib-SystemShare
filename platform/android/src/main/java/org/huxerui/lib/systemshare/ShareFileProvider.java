package org.huxerui.lib.systemshare;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.List;

/**
 * Zero-dependency read-only ContentProvider that safely exposes staged files under
 * {@code <cacheDir>/huxerui-systemshare/<session>/<filename>} to Android share targets.
 */
public final class ShareFileProvider extends ContentProvider {
    static final String AUTHORITY_SUFFIX = ".huxerui.systemshare.provider";
    static final String STAGING_ROOT_DIR = "huxerui-systemshare";
    private static final String PATH_PREFIX = "share";
    private static final String QUERY_MIME = "mime";
    private static final String[] DEFAULT_COLUMNS = {
            OpenableColumns.DISPLAY_NAME,
            OpenableColumns.SIZE,
    };

    public static String authority(Context context) {
        return context.getPackageName() + AUTHORITY_SUFFIX;
    }

    public static Uri uriForStagedFile(Context context, File stagedFile, String mimeType)
            throws IOException {
        final File root = stagingRoot(context).getCanonicalFile();
        final File canonical = stagedFile.getCanonicalFile();
        final File parent = canonical.getParentFile();
        if (parent == null || parent.getParentFile() == null ||
                !parent.getParentFile().equals(root) || !canonical.isFile()) {
            throw new SecurityException("File is outside the SystemShare staging directory");
        }
        final Uri.Builder builder = new Uri.Builder()
                .scheme("content")
                .authority(authority(context))
                .appendPath(PATH_PREFIX)
                .appendPath(parent.getName())
                .appendPath(canonical.getName());
        if (mimeType != null && !mimeType.isEmpty()) {
            builder.appendQueryParameter(QUERY_MIME, mimeType);
        }
        return builder.build();
    }

    private static File stagingRoot(Context context) {
        return new File(context.getCacheDir(), STAGING_ROOT_DIR);
    }

    private File resolveFile(Uri uri) throws FileNotFoundException {
        final Context context = getContext();
        if (context == null || uri == null) {
            throw new FileNotFoundException("Provider context or URI is unavailable");
        }
        final List<String> segments = uri.getPathSegments();
        if (segments == null || segments.size() != 3 || !PATH_PREFIX.equals(segments.get(0))) {
            throw new FileNotFoundException("Invalid share URI path");
        }
        final String session = segments.get(1);
        final String name = segments.get(2);
        if (!isSafeSegment(session) || !isSafeSegment(name)) {
            throw new SecurityException("Unsafe share URI segment");
        }
        try {
            final File root = stagingRoot(context).getCanonicalFile();
            final File target = new File(new File(root, session), name).getCanonicalFile();
            final File parent = target.getParentFile();
            if (parent == null || parent.getParentFile() == null ||
                    !parent.getParentFile().equals(root)) {
                throw new SecurityException("Resolved file escapes staging directory");
            }
            if (!target.isFile()) {
                throw new FileNotFoundException("Staged share file no longer exists");
            }
            return target;
        } catch (IOException error) {
            throw new FileNotFoundException("Unable to resolve staged share file");
        }
    }

    private static boolean isSafeSegment(String value) {
        return value != null && !value.isEmpty() && !value.equals(".") && !value.equals("..") &&
                value.indexOf('/') < 0 && value.indexOf('\\') < 0 && value.indexOf('\0') < 0;
    }

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection,
                        String[] selectionArgs, String sortOrder) {
        final File file;
        try {
            file = resolveFile(uri);
        } catch (FileNotFoundException error) {
            return new MatrixCursor(projection != null ? projection : DEFAULT_COLUMNS);
        }

        final String[] requested = projection != null ? projection : DEFAULT_COLUMNS;
        final String[] cols = new String[requested.length];
        final Object[] values = new Object[requested.length];
        int count = 0;
        for (String col : requested) {
            if (OpenableColumns.DISPLAY_NAME.equals(col)) {
                cols[count] = OpenableColumns.DISPLAY_NAME;
                values[count++] = file.getName();
            } else if (OpenableColumns.SIZE.equals(col)) {
                cols[count] = OpenableColumns.SIZE;
                values[count++] = file.length();
            }
        }
        final String[] trimmedCols = new String[count];
        final Object[] trimmedValues = new Object[count];
        System.arraycopy(cols, 0, trimmedCols, 0, count);
        System.arraycopy(values, 0, trimmedValues, 0, count);

        final MatrixCursor cursor = new MatrixCursor(trimmedCols, 1);
        cursor.addRow(trimmedValues);
        return cursor;
    }

    @Override
    public String getType(Uri uri) {
        if (uri != null) {
            final String explicit = uri.getQueryParameter(QUERY_MIME);
            if (explicit != null && !explicit.isEmpty() && explicit.indexOf('/') > 0) {
                return explicit;
            }
            final List<String> segments = uri.getPathSegments();
            if (segments != null && segments.size() == 3) {
                final String name = segments.get(2);
                final int dot = name.lastIndexOf('.');
                if (dot > 0 && dot + 1 < name.length()) {
                    final String ext = name.substring(dot + 1).toLowerCase();
                    final String mapped = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
                    if (mapped != null && !mapped.isEmpty()) {
                        return mapped;
                    }
                }
            }
        }
        return "application/octet-stream";
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!"r".equals(mode)) {
            throw new SecurityException("ShareFileProvider supports read-only access");
        }
        final File file = resolveFile(uri);
        return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        throw new UnsupportedOperationException("ShareFileProvider is read-only");
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException("ShareFileProvider is read-only");
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException("ShareFileProvider is read-only");
    }
}
