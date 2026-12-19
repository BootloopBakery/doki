package dev.doki.stereo;

import android.Manifest;
import android.app.Activity;
import android.content.*;
import android.content.pm.PackageManager;
import android.content.res.ColorStateList;
import android.graphics.*;
import android.graphics.drawable.GradientDrawable;
import android.hardware.camera2.*;
import android.hardware.camera2.params.*;
import android.media.*;
import android.net.Uri;
import android.os.*;
import android.provider.MediaStore;
import android.util.Log;
import android.view.*;
import android.widget.*;

import java.io.*;
import java.nio.ByteBuffer;
import java.util.*;

public final class DokiCamera extends Activity implements SurfaceHolder.Callback {
    static final String TAG = "DokiCamera";
    static final int MINT = 0xff91f5dd, WHITE = 0xfff8fbfb, DARK = 0xff101617;
    static final int W = 1280, H = 960;
    final Handler ui = new Handler(Looper.getMainLooper());
    CameraDevice device;
    CameraCaptureSession session;
    CameraCharacteristics info;
    ImageReader photos;
    SurfaceView view;
    TextView title, status, portrait, mono, strength;
    SeekBar slider;
    View shutter;
    long shotNumber;
    boolean active, ready, paired = true, opening, shooting, requested;
    int generation, level = 8;

    int dp(int x) {
        return Math.round(x * getResources().getDisplayMetrics().density);
    }

    GradientDrawable shape(int color, int border) {
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(color);
        bg.setCornerRadius(dp(50));
        if (border != 0) bg.setStroke(dp(4), border);
        return bg;
    }

    TextView text(String title, int sp, int color) {
        TextView t = new TextView(this);
        t.setGravity(Gravity.CENTER);
        t.setText(title);
        t.setTextSize(sp);
        t.setTextColor(color);
        t.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        return t;
    }

    LinearLayout row() {
        LinearLayout l = new LinearLayout(this);
        l.setGravity(Gravity.CENTER);
        return l;
    }

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        LinearLayout root = row();
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(DARK);
        root.setOnApplyWindowInsetsListener(
                (v, i) -> {
                    android.graphics.Insets a =
                            i.getInsets(
                                    WindowInsets.Type.systemBars()
                                            | WindowInsets.Type.displayCutout());
                    v.setPadding(a.left, a.top, a.right, a.bottom);
                    return i;
                });
        title = text("", 14, MINT);
        title.setLetterSpacing(0.13f);
        root.addView(title, -1, dp(48));
        FrameLayout stage = new FrameLayout(this);
        stage.setBackgroundColor(Color.BLACK);
        root.addView(stage, new LinearLayout.LayoutParams(-1, 0, 1));
        view = new SurfaceView(this);
        view.getHolder().setFixedSize(W, H);
        view.getHolder().addCallback(this);
        stage.addView(view, new FrameLayout.LayoutParams(-1, -1, Gravity.CENTER));
        stage.addOnLayoutChangeListener(
                (v, l, t, r, b, ol, ot, or, ob) -> {
                    int w = Math.min(r - l, (b - t) * H / W);
                    if (w > 0 && view.getLayoutParams().width != w)
                        view.setLayoutParams(
                                new FrameLayout.LayoutParams(w, w * W / H, Gravity.CENTER));
                });
        status = text("", 14, WHITE);
        status.setOnClickListener(
                v -> {
                    if (session == null) {
                        close();
                        requested = false;
                        start();
                    }
                });
        root.addView(status, -1, dp(40));
        LinearLayout control = row();
        strength = text("Depth  8", 14, MINT);
        control.addView(strength, dp(88), dp(44));
        slider = new SeekBar(this);
        slider.setMin(1);
        slider.setMax(15);
        slider.setProgress(level);
        slider.setThumbTintList(ColorStateList.valueOf(MINT));
        slider.setProgressTintList(ColorStateList.valueOf(MINT));
        slider.setContentDescription("Depth of field level");
        slider.setOnSeekBarChangeListener(
                new SeekBar.OnSeekBarChangeListener() {
                    public void onStartTrackingTouch(SeekBar s) {}

                    public void onStopTrackingTouch(SeekBar s) {
                        if (session != null && paired) preview();
                    }

                    public void onProgressChanged(SeekBar s, int value, boolean user) {
                        level = value;
                        strength.setText("Depth  " + level);
                    }
                });
        control.addView(slider, dp(224), dp(44));
        root.addView(control, -1, dp(46));
        LinearLayout modes = row();
        portrait = text("Portrait", 15, WHITE);
        mono = text("Mono", 15, WHITE);
        portrait.setOnClickListener(v -> select(true));
        mono.setOnClickListener(v -> select(false));
        modes.addView(portrait, dp(114), dp(42));
        modes.addView(mono, dp(114), dp(42));
        root.addView(modes, -1, dp(56));
        FrameLayout buttons = new FrameLayout(this);
        shutter = new View(this);
        shutter.setContentDescription("Take photo");
        shutter.setBackground(shape(WHITE, MINT));
        shutter.setOnClickListener(v -> takePhoto());
        buttons.addView(shutter, new FrameLayout.LayoutParams(dp(72), dp(72), Gravity.CENTER));
        root.addView(buttons, -1, dp(98));
        setContentView(root);
        select(true);
    }

    void select(boolean stereo) {
        if (shooting) return;
        close();
        paired = stereo;
        title.setText(paired ? "DOKI    /    REAR PAIR" : "DOKI    /    2 MP MONO");
        portrait.setBackground(shape(paired ? MINT : DARK, 0));
        mono.setBackground(shape(!paired ? MINT : DARK, 0));
        portrait.setTextColor(paired ? DARK : WHITE);
        mono.setTextColor(!paired ? DARK : WHITE);
        slider.setVisibility(paired ? View.VISIBLE : View.INVISIBLE);
        strength.setVisibility(slider.getVisibility());
        status.setText("Starting camera…");
        start();
    }

    @Override
    protected void onResume() {
        super.onResume();
        active = true;
        start();
    }

    @Override
    protected void onPause() {
        active = false;
        close();
        super.onPause();
    }

    public void surfaceCreated(SurfaceHolder h) {
        ready = true;
        start();
    }

    public void surfaceChanged(SurfaceHolder h, int f, int w, int ht) {}

    public void surfaceDestroyed(SurfaceHolder h) {
        ready = false;
        close();
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] p, int[] results) {
        super.onRequestPermissionsResult(code, p, results);
        if (results.length > 0 && results[0] == PackageManager.PERMISSION_GRANTED) start();
        else status.setText("Allow camera access to preview. Tap to retry.");
    }

    void close() {
        generation++;
        opening = false;
        shooting = false;
        shutter.setEnabled(false);
        shutter.setAlpha(.38f);
        if (session != null) {
            session.close();
            session = null;
        }
        if (device != null) {
            device.close();
            device = null;
        }
        if (photos != null) {
            photos.close();
            photos = null;
        }
    }

    void failed(String why) {
        Log.e(TAG, why);
        close();
        status.setText("Camera unavailable. Tap here to retry.");
    }

    void start() {
        if (!active || !ready || opening || device != null) return;
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            if (!requested) {
                requested = true;
                requestPermissions(new String[] {Manifest.permission.CAMERA}, 1);
            }
            return;
        }
        final int run = ++generation;
        opening = true;
        CameraManager mgr = getSystemService(CameraManager.class);
        String id = paired ? "3" : "2";
        try {
            info = mgr.getCameraCharacteristics(id);
            if (paired && !info.getPhysicalCameraIds().containsAll(Arrays.asList("0", "2")))
                throw new IllegalStateException("Rear pair missing");
            mgr.openCamera(
                    id,
                    new CameraDevice.StateCallback() {
                        public void onOpened(CameraDevice d) {
                            if (run != generation) {
                                d.close();
                                return;
                            }
                            opening = false;
                            device = d;
                            try {
                                photos =
                                        ImageReader.newInstance(
                                                paired ? 3648 : 1600,
                                                paired ? 2736 : 1200,
                                                ImageFormat.JPEG,
                                                2);
                                photos.setOnImageAvailableListener(
                                        r -> {
                                            if (run == generation) receive(r);
                                        },
                                        ui);
                                SessionConfiguration cfg =
                                        new SessionConfiguration(
                                                SessionConfiguration.SESSION_REGULAR,
                                                Arrays.asList(
                                                        new OutputConfiguration(
                                                                view.getHolder().getSurface()),
                                                        new OutputConfiguration(
                                                                photos.getSurface())),
                                                getMainExecutor(),
                                                new CameraCaptureSession.StateCallback() {
                                                    public void onConfigureFailed(
                                                            CameraCaptureSession s) {
                                                        if (run == generation)
                                                            failed("Stream configuration failed");
                                                    }

                                                    public void onConfigured(
                                                            CameraCaptureSession s) {
                                                        if (run != generation) {
                                                            s.close();
                                                            return;
                                                        }
                                                        session = s;
                                                        preview();
                                                    }
                                                });
                                cfg.setSessionParameters(request(false));
                                d.createCaptureSession(cfg);
                            } catch (Exception e) {
                                failed(e.toString());
                            }
                        }

                        public void onDisconnected(CameraDevice d) {
                            d.close();
                            if (run == generation) failed("Disconnected");
                        }

                        public void onError(CameraDevice d, int code) {
                            d.close();
                            if (run == generation) failed("Camera error " + code);
                        }
                    },
                    ui);
        } catch (Exception e) {
            failed(e.toString());
        }
    }

    // The logical ID defaults to one sensor unless mode 1 is in the session parameters.
    @SuppressWarnings({"unchecked", "rawtypes"})
    CaptureRequest request(boolean still) throws CameraAccessException {
        CaptureRequest.Builder b =
                device.createCaptureRequest(
                        still
                                ? CameraDevice.TEMPLATE_STILL_CAPTURE
                                : CameraDevice.TEMPLATE_PREVIEW);
        b.addTarget(still ? photos.getSurface() : view.getHolder().getSurface());
        if (still)
            b.set(
                    CaptureRequest.JPEG_ORIENTATION,
                    info.get(CameraCharacteristics.SENSOR_ORIENTATION));
        if (paired) {
            int keys = 0;
            for (CaptureRequest.Key key : info.getAvailableCaptureRequestKeys()) {
                switch (key.getName()) {
                    case "com.mediatek.multicamfeature.multiCamFeatureMode":
                        b.set(key, new int[] {1});
                        break;
                    case "com.mediatek.vsdoffeature.vsdofFeaturePreviewMode":
                        b.set(key, new int[] {1});
                        break;
                    case "com.mediatek.vsdoffeature.vsdofFeaturePreviewSize":
                        b.set(key, new int[] {W, H});
                        break;
                    case "com.mediatek.stereofeature.doflevel":
                        b.set(key, new int[] {level});
                        break;
                    default:
                        continue;
                }
                keys++;
            }
            if (keys != 4) throw new IllegalStateException("Missing stereo controls");
        }
        return b.build();
    }

    void preview() {
        try {
            session.setRepeatingRequest(
                    request(false),
                    new CameraCaptureSession.CaptureCallback() {
                        boolean started;

                        public void onCaptureCompleted(
                                CameraCaptureSession s,
                                CaptureRequest req,
                                TotalCaptureResult result) {
                            if (session != s || shooting) return;
                            if (!started) {
                                started = true;
                                shutter.setEnabled(true);
                                shutter.setAlpha(1f);
                                Log.i(TAG, "Live preview " + device.getId() + " depth " + level);
                            }
                            String msg = paired ? "Rear pair active" : "Monochrome sensor active";
                            if (paired)
                                for (CaptureResult.Key<?> key : result.getKeys()) {
                                    if (!"com.mediatek.stereofeature.stereowarning"
                                            .equals(key.getName())) continue;
                                    Object val = result.get(key);
                                    if (val instanceof int[]
                                            && ((int[]) val).length > 0
                                            && ((int[]) val)[0] != 0)
                                        msg = "Check light and subject distance";
                                }
                            if (!msg.contentEquals(status.getText())) status.setText(msg);
                        }
                    },
                    ui);
        } catch (Exception e) {
            failed(e.toString());
        }
    }

    void takePhoto() {
        if (shooting || session == null) return;
        shooting = true;
        shutter.setAlpha(.38f);
        status.setText("Taking photo…");
        final long shot = ++shotNumber;
        final int run = generation;
        try {
            session.capture(
                    request(true),
                    new CameraCaptureSession.CaptureCallback() {
                        public void onCaptureFailed(
                                CameraCaptureSession s, CaptureRequest r, CaptureFailure f) {
                            if (s == session) failed("Still capture failed");
                        }
                    },
                    ui);
            ui.postDelayed(
                    () -> {
                        if (run == generation && shooting && shotNumber == shot)
                            failed("Still capture timed out");
                    },
                    10000);
        } catch (Exception e) {
            failed(e.toString());
        }
    }

    void receive(ImageReader r) {
        if (!shooting) return;
        byte[] jpeg;
        try (Image im = r.acquireNextImage()) {
            if (im == null) return;
            ByteBuffer data = im.getPlanes()[0].getBuffer();
            jpeg = new byte[data.remaining()];
            data.get(jpeg);
        } catch (Exception e) {
            failed(e.toString());
            return;
        }
        shooting = false;
        shutter.setAlpha(1f);
        String name =
                "Doki_" + (paired ? "Portrait_" : "Mono_") + System.currentTimeMillis() + ".jpg";
        new Thread(
                        () -> {
                            ContentResolver cr = getContentResolver();
                            ContentValues row = new ContentValues();
                            row.put(MediaStore.Images.Media.DISPLAY_NAME, name);
                            row.put(MediaStore.Images.Media.MIME_TYPE, "image/jpeg");
                            row.put(MediaStore.Images.Media.RELATIVE_PATH, "DCIM/Doki");
                            row.put(MediaStore.Images.Media.IS_PENDING, 1);
                            Uri uri = null;
                            try {
                                uri = cr.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, row);
                                if (uri == null) throw new IOException("No media entry");
                                try (OutputStream out = cr.openOutputStream(uri)) {
                                    out.write(jpeg);
                                }
                                row.clear();
                                row.put(MediaStore.Images.Media.IS_PENDING, 0);
                                if (cr.update(uri, row, null, null) != 1)
                                    throw new IOException("Could not publish");
                                toast("Saved to DCIM/Doki");
                            } catch (Exception e) {
                                if (uri != null)
                                    try {
                                        cr.delete(uri, null, null);
                                    } catch (Exception ignored) {
                                    }
                                toast("Could not save photo");
                            }
                        })
                .start();
    }

    void toast(String msg) {
        ui.post(() -> Toast.makeText(getApplicationContext(), msg, Toast.LENGTH_SHORT).show());
    }
}
