package org.huxerui.lib.systemshare;

import android.content.Context;
import android.content.ContextWrapper;
import android.net.Uri;
import android.os.ParcelFileDescriptor;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

public final class ShareFileProviderTest {
    private File tempRoot;
    private File cacheDir;
    private Context fakeContext;

    @Before
    public void setUp() throws IOException {
        tempRoot = Files.createTempDirectory("huxerui-systemshare-junit").toFile();
        cacheDir = new File(tempRoot, "cache");
        assertTrue(cacheDir.mkdirs());
        fakeContext = new ContextWrapper(null) {
            @Override
            public String getPackageName() {
                return "org.huxerui.test.app";
            }

            @Override
            public File getCacheDir() {
                return cacheDir;
            }
        };
    }

    @After
    public void tearDown() {
        deleteRecursively(tempRoot);
    }

    @Test
    public void authorityUsesPackageNameSuffix() {
        assertEquals("org.huxerui.test.app.huxerui.systemshare.provider",
                ShareFileProvider.authority(fakeContext));
    }

    @Test
    public void rejectsFileOutsideStagingDirectory() throws IOException {
        final File outside = new File(tempRoot, "secret.txt");
        writeUtf8(outside, "sensitive");
        try {
            ShareFileProvider.uriForStagedFile(fakeContext, outside, "text/plain");
            fail("Expected SecurityException for file outside staging root");
        } catch (SecurityException expected) {
            assertNotNull(expected.getMessage());
        }
    }

    @Test
    public void rejectsFileDirectlyInStagingRootWithoutSessionDir() throws IOException {
        final File root = new File(cacheDir, ShareFileProvider.STAGING_ROOT_DIR);
        assertTrue(root.mkdirs());
        final File direct = new File(root, "direct.txt");
        writeUtf8(direct, "direct");
        try {
            ShareFileProvider.uriForStagedFile(fakeContext, direct, "text/plain");
            fail("Expected SecurityException when session subdirectory is missing");
        } catch (SecurityException expected) {
            assertNotNull(expected.getMessage());
        }
    }

    @Test
    public void rejectsDirectoryInsteadOfOrdinaryFile() {
        final File sessionDir = new File(new File(cacheDir, ShareFileProvider.STAGING_ROOT_DIR), "session-1");
        assertTrue(sessionDir.mkdirs());
        final File nestedDir = new File(sessionDir, "subdir");
        assertTrue(nestedDir.mkdirs());
        try {
            ShareFileProvider.uriForStagedFile(fakeContext, nestedDir, "application/octet-stream");
            fail("Expected SecurityException for directory entry");
        } catch (SecurityException | IOException expected) {
            assertNotNull(expected.getMessage());
        }
    }

    @Test
    public void providerRejectsWriteOpenAndMutations() {
        final ShareFileProvider provider = new ShareFileProvider();
        try {
            provider.openFile(null, "w");
            fail("Expected SecurityException for write mode");
        } catch (SecurityException expected) {
            assertNotNull(expected.getMessage());
        } catch (IOException unexpected) {
            fail("Unexpected IOException: " + unexpected);
        }

        try {
            provider.insert(null, null);
            fail("Expected UnsupportedOperationException for insert");
        } catch (UnsupportedOperationException expected) {
            assertNotNull(expected.getMessage());
        }

        try {
            provider.delete(null, null, null);
            fail("Expected UnsupportedOperationException for delete");
        } catch (UnsupportedOperationException expected) {
            assertNotNull(expected.getMessage());
        }

        try {
            provider.update(null, null, null, null);
            fail("Expected UnsupportedOperationException for update");
        } catch (UnsupportedOperationException expected) {
            assertNotNull(expected.getMessage());
        }
    }

    private static void writeUtf8(File file, String content) throws IOException {
        try (FileOutputStream out = new FileOutputStream(file)) {
            out.write(content.getBytes(StandardCharsets.UTF_8));
        }
    }

    private static void deleteRecursively(File entry) {
        if (entry == null || !entry.exists()) return;
        if (entry.isDirectory()) {
            final File[] children = entry.listFiles();
            if (children != null) {
                for (File child : children) {
                    deleteRecursively(child);
                }
            }
        }
        entry.delete();
    }
}
