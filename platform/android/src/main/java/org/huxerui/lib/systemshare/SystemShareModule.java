package org.huxerui.lib.systemshare;

import android.app.Activity;
import android.app.Application;
import android.app.PendingIntent;
import android.content.ActivityNotFoundException;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.IntentSender;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

import org.huxerui.HuxerUIPlatformChannel;
import org.huxerui.HuxerUIPlatformModule;
import org.huxerui.HuxerUIView;
import org.huxerui.PlatformPayload;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public final class SystemShareModule implements HuxerUIPlatformModule {
    public static final class WindowFactory implements HuxerUIPlatformModule.WindowFactory {
        @Override
        public HuxerUIPlatformModule create(HuxerUIView view, PlatformPayload options,
                                            HuxerUIPlatformChannel.Events events) {
            return new SystemShareModule(view.getContext(), activityFor(view.getContext()));
        }
    }

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final AtomicInteger REQUEST_SEQ = new AtomicInteger(1);

    private final Context appContext;
    private final Activity activity;
    private Runnable activeCleanup;

    private SystemShareModule(Context context, Activity activity) {
        this.appContext = context.getApplicationContext();
        this.activity = activity;
    }

    @Override
    public HuxerUIPlatformChannel.Cancellation invoke(String method, PlatformPayload input,
                                                      HuxerUIPlatformChannel.Result result) {
        try {
            if ("share".equals(method)) {
                return share(input, result);
            }
            result.fail("share/unsupported", "Unknown share operation: " + method,
                    PlatformPayload.nullValue());
        } catch (ActivityNotFoundException error) {
            result.fail("share/unsupported", "No target application available to share this content",
                    PlatformPayload.nullValue());
        } catch (IOException error) {
            result.fail("share/read", diagnostic(error), PlatformPayload.nullValue());
        } catch (RuntimeException error) {
            result.fail("share/system", diagnostic(error), PlatformPayload.nullValue());
        }
        return null;
    }

    @Override
    public void dispose() {
        cleanupActive();
    }

    private HuxerUIPlatformChannel.Cancellation share(PlatformPayload input,
                                                      HuxerUIPlatformChannel.Result result)
            throws IOException {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            result.fail("share/unavailable", "The originating Android Activity is unavailable",
                    PlatformPayload.nullValue());
            return null;
        }

        final Map<String, PlatformPayload> fields = input.fields();
        final String title = optionalString(fields, "title");
        final String text = optionalString(fields, "text");
        final String url = optionalString(fields, "url");
        final String chooserTitle = optionalString(fields, "chooserTitle");
        final String commonMime = optionalString(fields, "commonMime");

        final ArrayList<Uri> streamUris = new ArrayList<>();
        final PlatformPayload filesPayload = fields.get("files");
        if (filesPayload != null && !filesPayload.isNull()) {
            final List<PlatformPayload> entries = filesPayload.elements();
            for (PlatformPayload entry : entries) {
                final Map<String, PlatformPayload> item = entry.fields();
                final String path = item.get("path").requireString();
                final String mime = optionalString(item, "mime");
                final Uri uri = ShareFileProvider.uriForStagedFile(appContext, new File(path), mime);
                streamUris.add(uri);
            }
        }

        final Intent sendIntent;
        if (streamUris.size() > 1) {
            sendIntent = new Intent(Intent.ACTION_SEND_MULTIPLE);
            sendIntent.setType(commonMime != null && !commonMime.isEmpty() ? commonMime : "*/*");
            sendIntent.putParcelableArrayListExtra(Intent.EXTRA_STREAM, streamUris);
        } else if (streamUris.size() == 1) {
            sendIntent = new Intent(Intent.ACTION_SEND);
            sendIntent.setType(commonMime != null && !commonMime.isEmpty() ? commonMime : "*/*");
            sendIntent.putExtra(Intent.EXTRA_STREAM, streamUris.get(0));
        } else {
            sendIntent = new Intent(Intent.ACTION_SEND);
            sendIntent.setType("text/plain");
        }

        final String combinedText = combineTextAndUrl(text, url);
        if (combinedText != null && !combinedText.isEmpty()) {
            sendIntent.putExtra(Intent.EXTRA_TEXT, combinedText);
        }
        if (title != null && !title.isEmpty()) {
            sendIntent.putExtra(Intent.EXTRA_SUBJECT, title);
            sendIntent.putExtra(Intent.EXTRA_TITLE, title);
        }

        if (!streamUris.isEmpty()) {
            final ClipData clipData = ClipData.newUri(
                    appContext.getContentResolver(),
                    title != null && !title.isEmpty() ? title : "Shared files",
                    streamUris.get(0));
            for (int i = 1; i < streamUris.size(); ++i) {
                clipData.addItem(new ClipData.Item(streamUris.get(i)));
            }
            sendIntent.setClipData(clipData);
            sendIntent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        }

        final int seq = REQUEST_SEQ.getAndIncrement();
        final String action = appContext.getPackageName() + ".huxerui.systemshare.CHOSEN." + seq;
        final AtomicBoolean settled = new AtomicBoolean(false);
        final Application application = activity.getApplication();

        final BroadcastReceiver[] receiverRef = new BroadcastReceiver[1];
        final Application.ActivityLifecycleCallbacks[] lifecycleRef =
                new Application.ActivityLifecycleCallbacks[1];

        final Runnable cleanup = () -> {
            if (receiverRef[0] != null) {
                try {
                    appContext.unregisterReceiver(receiverRef[0]);
                } catch (RuntimeException ignored) {
                }
                receiverRef[0] = null;
            }
            if (lifecycleRef[0] != null && application != null) {
                application.unregisterActivityLifecycleCallbacks(lifecycleRef[0]);
                lifecycleRef[0] = null;
            }
            if (activeCleanup != null) {
                activeCleanup = null;
            }
        };

        final java.util.function.Consumer<String> finish = targetId -> {
            if (!settled.compareAndSet(false, true)) return;
            cleanup.run();
            final Map<String, PlatformPayload> out = new HashMap<>();
            out.put("status", PlatformPayload.string("dispatched"));
            if (targetId != null && !targetId.isEmpty()) {
                out.put("targetId", PlatformPayload.string(targetId));
            }
            result.complete(PlatformPayload.object(out));
        };

        receiverRef[0] = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                ComponentName chosen = null;
                if (intent != null) {
                    if (Build.VERSION.SDK_INT >= 33) {
                        chosen = intent.getParcelableExtra(
                                Intent.EXTRA_CHOSEN_COMPONENT, ComponentName.class);
                    } else {
                        chosen = legacyChosenComponent(intent);
                    }
                }
                final String targetId = chosen != null ? chosen.flattenToString() : null;
                MAIN.post(() -> finish.accept(targetId));
            }
        };

        final IntentFilter filter = new IntentFilter(action);
        if (Build.VERSION.SDK_INT >= 33) {
            appContext.registerReceiver(receiverRef[0], filter, Context.RECEIVER_NOT_EXPORTED);
        } else {
            appContext.registerReceiver(receiverRef[0], filter);
        }

        if (application != null) {
            lifecycleRef[0] = new Application.ActivityLifecycleCallbacks() {
                private boolean paused = false;

                @Override public void onActivityCreated(Activity a, Bundle b) {}
                @Override public void onActivityStarted(Activity a) {}

                @Override
                public void onActivityPaused(Activity a) {
                    if (a == activity) {
                        paused = true;
                    }
                }

                @Override
                public void onActivityResumed(Activity a) {
                    if (a == activity && paused) {
                        // Give EXTRA_CHOSEN_COMPONENT broadcast a brief turn to deliver if one fired.
                        MAIN.postDelayed(() -> finish.accept(null), 150);
                    }
                }

                @Override public void onActivityStopped(Activity a) {}
                @Override public void onActivitySaveInstanceState(Activity a, Bundle b) {}

                @Override
                public void onActivityDestroyed(Activity a) {
                    if (a == activity) {
                        MAIN.post(() -> finish.accept(null));
                    }
                }
            };
            application.registerActivityLifecycleCallbacks(lifecycleRef[0]);
        }

        activeCleanup = cleanup;

        final Intent callbackIntent = new Intent(action);
        callbackIntent.setPackage(appContext.getPackageName());
        int piFlags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= 31) {
            piFlags |= PendingIntent.FLAG_MUTABLE;
        }
        final PendingIntent pending = PendingIntent.getBroadcast(
                appContext, seq, callbackIntent, piFlags);
        final IntentSender sender = pending.getIntentSender();

        final Intent chooser = Intent.createChooser(
                sendIntent,
                chooserTitle != null && !chooserTitle.isEmpty() ? chooserTitle : title,
                sender);
        if (!streamUris.isEmpty()) {
            chooser.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        }

        try {
            activity.startActivity(chooser);
        } catch (RuntimeException error) {
            settled.set(true);
            cleanup.run();
            throw error;
        }

        return () -> {
            if (settled.compareAndSet(false, true)) {
                MAIN.post(cleanup);
            }
        };
    }

    @SuppressWarnings("deprecation")
    private static ComponentName legacyChosenComponent(Intent intent) {
        return intent.getParcelableExtra(Intent.EXTRA_CHOSEN_COMPONENT);
    }

    private void cleanupActive() {
        if (activeCleanup != null) {
            activeCleanup.run();
        }
    }

    private static String combineTextAndUrl(String text, String url) {
        final boolean hasText = text != null && !text.isEmpty();
        final boolean hasUrl = url != null && !url.isEmpty();
        if (hasText && hasUrl) return text + "\n" + url;
        if (hasText) return text;
        if (hasUrl) return url;
        return null;
    }

    private static String optionalString(Map<String, PlatformPayload> fields, String key) {
        final PlatformPayload value = fields.get(key);
        return value != null && !value.isNull() ? value.requireString() : null;
    }

    private static Activity activityFor(Context context) {
        Context current = context;
        while (current instanceof ContextWrapper) {
            if (current instanceof Activity) {
                return (Activity) current;
            }
            current = ((ContextWrapper) current).getBaseContext();
        }
        return null;
    }

    private static String diagnostic(Throwable error) {
        final String message = error.getMessage();
        return message != null && !message.isEmpty()
                ? message
                : error.getClass().getSimpleName();
    }
}
