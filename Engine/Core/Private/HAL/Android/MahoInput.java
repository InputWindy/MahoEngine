package org.maho.hal;

import android.app.Activity;
import android.content.Context;
import android.graphics.Rect;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.text.Editable;
import android.text.InputType;
import android.text.TextUtils;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewTreeObserver;
import android.view.WindowInsets;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;
import android.widget.FrameLayout;

import java.util.HashMap;

/** NativeActivity wiring. All View access runs on the Android UI thread.
 *  The native route is a generation number, never a pointer to C++ storage. */
public final class MahoInput implements SensorEventListener {
    private final Activity host;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private Editor editor;
    private View content;
    private final ViewTreeObserver.OnGlobalLayoutListener layout = this::reportLayout;
    private Rect sentInsets;
    private long route;
    private boolean closed;
    private boolean paused;
    private boolean capture, wantsCapture;
    private long pointerTicket;
    private final HashMap<Integer,Vibrator> pulses = new HashMap<>();
    private final float[] motion = new float[8];
    private boolean motionEnabled;
    private boolean sampling;

    public MahoInput(Activity activity) { host = activity; }

    private static native void deliver(long route, long session, int type, String text,
                                       int a, int b, int c, int d);

    private InputMethodManager ime() {
        return (InputMethodManager)host.getSystemService(Context.INPUT_METHOD_SERVICE);
    }

    // A non-drawing proxy gives the OS its normal InputConnection. It occupies
    // only the caret area, never renders the game's text or selection.
    private final class Editor extends EditText {
        long session;
        int keyboard = -1;
        boolean updating, posted;
        final Rect previous = new Rect();
        Editor() {
            super(host);
            setAlpha(0);
            setBackground(null);
            setPadding(0, 0, 0, 0);
            setFocusableInTouchMode(true);
            setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO_EXCLUDE_DESCENDANTS);
            setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
            setSaveEnabled(false);
            setCursorVisible(false);
            setLongClickable(false);
            setOnEditorActionListener((view, action, key) -> {
                if (session == 0 || action == EditorInfo.IME_ACTION_NONE) return false;
                if (key == null || key.getAction() == KeyEvent.ACTION_DOWN) {
                    flush();
                    deliver(route, session, 1, null, 0,0,0,0);
                }
                return true;
            });
            setOnApplyWindowInsetsListener((view, insets) -> {
                reportKeyboard(insets);
                return insets;
            });
        }
        @Override public boolean onTouchEvent(android.view.MotionEvent event) { return false; }
        @Override protected void onTextChanged(CharSequence s, int start, int before, int count) {
            super.onTextChanged(s, start, before, count);
            changed();
        }
        @Override protected void onSelectionChanged(int a, int b) {
            super.onSelectionChanged(a,b);
            changed();
        }
        @Override public android.view.inputmethod.InputConnection onCreateInputConnection(EditorInfo info) {
            if (session == 0) return null;
            android.view.inputmethod.InputConnection connection = super.onCreateInputConnection(info);
            if (connection == null) return null;
            return new android.view.inputmethod.InputConnectionWrapper(connection, false) {
                @Override public boolean finishComposingText() {
                    boolean result = super.finishComposingText(); changed(); return result;
                }
                @Override public boolean setComposingRegion(int start, int end) {
                    boolean result = super.setComposingRegion(start, end); changed(); return result;
                }
            };
        }
        void changed() {
            if (session == 0 || updating || posted) return;
            posted = true;
            ui.post(() -> { if (posted && editor == this) flush(); });
        }
        void flush() {
            posted = false;
            if (session == 0 || closed) return;
            Editable text = getText();
            int a = Math.max(0, getSelectionStart()), b = Math.max(0, getSelectionEnd());
            int start = BaseInputConnection.getComposingSpanStart(text);
            int end = BaseInputConnection.getComposingSpanEnd(text);
            deliver(route, session, 0, text.toString(), Math.min(a,b), Math.max(a,b), start, end);
        }
        void reportKeyboard(WindowInsets insets) {
            if (session == 0 || insets == null) return;
            View root = getRootView();
            int bottom = Build.VERSION.SDK_INT >= 30 ? Api30.height(insets) :
                Math.max(0, insets.getSystemWindowInsetBottom() - insets.getStableInsetBottom());
            Rect frame = new Rect();
            if (bottom > 0 && content != null) {
                int[] origin = new int[2];
                content.getLocationInWindow(origin);
                int top = Math.max(0, root.getHeight() - bottom - origin[1]);
                if (top < content.getHeight()) frame.set(0, top, content.getWidth(), content.getHeight());
            }
            if (frame.equals(previous)) return;
            previous.set(frame);
            deliver(route,session,3,null,frame.left,frame.top,frame.width(),frame.height());
        }
        @Override public void onWindowFocusChanged(boolean focused) {
            super.onWindowFocusChanged(focused);
            if (!focused && editor == this) {
                endText(true);
                releaseCapture();
            }
        }
        @Override public void onPointerCaptureChange(boolean captured) {
            super.onPointerCaptureChange(captured);
            if (editor == this && !closed) {
                if (captured && (!wantsCapture || paused || !hasWindowFocus())) {
                    releasePointerCapture();
                    return;
                }
                if (captured == capture) return;
                capture = captured;
                if (!captured) wantsCapture = false;
                deliver(route, pointerTicket, captured ? 4 : 5, null, 0,0,0,0);
            }
        }
    }

    private static final class Api30 {
        static Rect safe(WindowInsets insets) {
            android.graphics.Insets bars = insets.getInsets(WindowInsets.Type.systemBars() |
                                                          WindowInsets.Type.displayCutout());
            return new Rect(bars.left,bars.top,bars.right,bars.bottom);
        }
        static int height(WindowInsets insets) {
            return insets.getInsets(WindowInsets.Type.ime()).bottom;
        }
    }

    private Editor ensureEditor() {
        if (editor == null) {
            editor = new Editor();
            host.addContentView(editor, new FrameLayout.LayoutParams(1,1));
        }
        return editor;
    }

    @SuppressWarnings("deprecation")
    private void reportLayout() {
        if (closed || route == 0 || content == null) return;
        View root = content.getRootView();
        WindowInsets insets = root.getRootWindowInsets();
        if (insets == null || !content.isLaidOut()) return;
        // Stable bars exclude the keyboard on older versions. Account for
        // system bars already consumed by the host's content frame.
        Rect safe = Build.VERSION.SDK_INT >= 30 ? Api30.safe(insets) :
            new Rect(insets.getStableInsetLeft(),insets.getStableInsetTop(),
                     insets.getStableInsetRight(),insets.getStableInsetBottom());
        int[] origin = new int[2];
        content.getLocationInWindow(origin);
        safe.left = Math.max(0, safe.left - origin[0]);
        safe.top = Math.max(0, safe.top - origin[1]);
        safe.right = Math.max(0, safe.right - (root.getWidth() - origin[0] - content.getWidth()));
        safe.bottom = Math.max(0, safe.bottom - (root.getHeight() - origin[1] - content.getHeight()));
        if (!safe.equals(sentInsets)) {
            sentInsets = safe;
            deliver(route,0,6,null,safe.left,safe.top,safe.right,safe.bottom);
        }
        if (editor != null) editor.reportKeyboard(insets);
    }

    private void detach() {
        if (content != null) {
            ViewTreeObserver tree = content.getViewTreeObserver();
            if (tree.isAlive()) tree.removeOnGlobalLayoutListener(layout);
            content = null;
        }
        sentInsets = null;
        removeEditor();
        route = 0;
    }

    public void bind(long owner) {
        ui.post(() -> {
            if (closed) return;
            if (route == owner) return;
            detach();
            route = owner;
            content = host.findViewById(android.R.id.content);
            if (content != null) {
                content.getViewTreeObserver().addOnGlobalLayoutListener(layout);
                reportLayout();
            }
        });
    }

    public void unbind(long owner) {
        ui.post(() -> {
            if (route == owner) detach();
        });
    }

    public void edit(long owner, long token, String text, int start, int end, int markedStart, int markedEnd, int kind,
                     int x, int y, int width, int height) {
        ui.post(() -> {
            if (route != owner || closed) return;
            if (token == 0) { endText(false); return; }
            if (paused) { deliver(owner,token,2,null,0,0,0,0); return; }
            Editor view = ensureEditor();
            boolean fresh = view.session != token;
            if (fresh && view.session != 0) endText(false);
            view.session = token;
            view.updating = true;
            boolean typeChanged = view.keyboard != kind;
            if (fresh || typeChanged) {
                view.keyboard = kind;
                int type = InputType.TYPE_CLASS_TEXT;
                if (kind == 1) type = InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL;
                if (kind == 2) type |= InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS;
                if (kind == 3) type |= InputType.TYPE_TEXT_VARIATION_PASSWORD;
                if (kind == 4) type |= InputType.TYPE_TEXT_FLAG_MULTI_LINE;
                // A keyboard hint must not install a numeric filter: it can
                // shorten the supplied document and invalidate its selection.
                view.setRawInputType(type);
                view.setImeOptions(EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN |
                                   (kind == 4 ? EditorInfo.IME_ACTION_NONE : EditorInfo.IME_ACTION_DONE));
            }
            boolean replaced = !TextUtils.equals(view.getText(), text);
            if (replaced) view.setText(text);
            if (fresh || replaced || BaseInputConnection.getComposingSpanStart(view.getText()) != markedStart ||
                BaseInputConnection.getComposingSpanEnd(view.getText()) != markedEnd) {
                BaseInputConnection connection = new BaseInputConnection(view, true) {
                    @Override public Editable getEditable() { return view.getText(); }
                };
                if (markedStart >= 0 && markedEnd > markedStart)
                    connection.setComposingRegion(markedStart, markedEnd);
                else BaseInputConnection.removeComposingSpans(view.getText());
            }
            if (view.getSelectionStart() != start || view.getSelectionEnd() != end)
                view.setSelection(start,end);
            view.setX(x); view.setY(y);
            ViewGroup.LayoutParams params = view.getLayoutParams();
            params.width = Math.max(1,width);
            params.height = Math.max(1,height);
            view.setLayoutParams(params);
            view.updating = false;
            if (!view.requestFocus()) { endText(true); return; }
            if (fresh || typeChanged || replaced) ime().restartInput(view);
            if (fresh) {
                view.post(() -> {
                    if (route == owner && editor == view && view.session == token && !paused)
                        ime().showSoftInput(view, InputMethodManager.SHOW_IMPLICIT);
                });
                view.requestApplyInsets();
            }
        });
    }

    private void endText(boolean cancelled) {
        if (editor == null || editor.session == 0) return;
        long session = editor.session;
        editor.session = 0;
        editor.posted = false;
        ime().hideSoftInputFromWindow(editor.getWindowToken(), 0);
        if (!editor.previous.isEmpty()) deliver(route,session,3,null,0,0,0,0);
        editor.previous.setEmpty();
        editor.setText("");
        if (!wantsCapture) editor.clearFocus();
        if (cancelled) deliver(route,session,2,null,0,0,0,0);
    }

    public boolean dismissText() {
        if (editor == null || editor.session == 0) return false;
        endText(true);
        return true;
    }

    private void releaseCapture() {
        wantsCapture = false;
        if (editor == null) return;
        editor.releasePointerCapture();
        if (editor.session == 0) editor.clearFocus();
    }

    public void pointer(long owner, long ticket, boolean enabled) {
        ui.post(() -> {
            if (owner != route || closed) return;
            if (!enabled) { releaseCapture(); return; }
            if (paused || !host.hasWindowFocus()) {
                deliver(owner,ticket,5,null,0,0,0,0);
                return;
            }
            Editor view = ensureEditor();
            pointerTicket = ticket;
            wantsCapture = view.requestFocus();
            if (wantsCapture) view.requestPointerCapture();
            else deliver(owner,ticket,5,null,0,0,0,0);
        });
    }

    private void removeEditor() {
        if (editor == null) return;
        endText(true);
        releaseCapture();
        if (editor.getParent() instanceof ViewGroup)
            ((ViewGroup)editor.getParent()).removeView(editor);
        editor = null;
        capture = false;
    }

    public int[] gamepads() {
        int[] ids = InputDevice.getDeviceIds();
        int[] result = new int[ids.length];
        int count = 0;
        for (int id : ids) {
            InputDevice device = InputDevice.getDevice(id);
            if (device != null && !device.isVirtual() &&
                (device.supportsSource(InputDevice.SOURCE_GAMEPAD) || device.supportsSource(InputDevice.SOURCE_JOYSTICK)))
                result[count++] = id;
        }
        return java.util.Arrays.copyOf(result,count);
    }
    public byte[] gamepadName(int id) {
        InputDevice device = InputDevice.getDevice(id);
        return device == null ? null : device.getName().getBytes(java.nio.charset.StandardCharsets.UTF_8);
    }

    @SuppressWarnings("deprecation")
    private Vibrator device(int id) {
        if (id == -1) return (Vibrator)host.getSystemService(Context.VIBRATOR_SERVICE);
        InputDevice device = InputDevice.getDevice(id);
        return device == null ? null : device.getVibrator();
    }

    public boolean canVibrate(int id) {
        Vibrator v = device(id);
        return v != null && v.hasVibrator();
    }

    public synchronized boolean vibrate(int id, int amplitude, int ms) {
        Vibrator old = pulses.remove(id);
        if (old != null) old.cancel();
        if (ms == 0) return true;
        if (paused || closed) return false;
        Vibrator v = device(id);
        if (v == null || !v.hasVibrator()) return false;
        v.vibrate(VibrationEffect.createOneShot(ms, amplitude));
        pulses.put(id,v);
        return true;
    }
    private void stopPulses() {
        for (Vibrator v : pulses.values()) v.cancel();
        pulses.clear();
    }

    private boolean startSensors() {
        SensorManager manager = (SensorManager)host.getSystemService(Context.SENSOR_SERVICE);
        if (manager == null) return false;
        for (int type : new int[]{Sensor.TYPE_ACCELEROMETER, Sensor.TYPE_GYROSCOPE}) {
            Sensor sensor = manager.getDefaultSensor(type);
            if (sensor != null)
                sampling |= manager.registerListener(this,sensor,SensorManager.SENSOR_DELAY_GAME,ui);
        }
        return sampling;
    }

    private void stopSensors() {
        if (sampling) ((SensorManager)host.getSystemService(Context.SENSOR_SERVICE)).unregisterListener(this);
        sampling = false;
        java.util.Arrays.fill(motion,0);
    }
    public synchronized boolean enableMotion(boolean enabled) {
        stopSensors();
        motionEnabled = enabled && !closed && !paused && startSensors();
        return !enabled || motionEnabled;
    }
    @Override public synchronized void onSensorChanged(SensorEvent event) {
        if (!sampling || paused || closed) return;
        int offset = event.sensor.getType() == Sensor.TYPE_ACCELEROMETER ? 0 : 4;
        System.arraycopy(event.values,0,motion,offset,3);
        motion[offset+3] = 1;
    }
    @Override public void onAccuracyChanged(Sensor sensor, int accuracy) {}
    public synchronized float[] readMotion() { return motion.clone(); }
    public synchronized void closeDevices() {
        motionEnabled = false; stopSensors(); stopPulses();
    }
    public synchronized void pause() {
        paused = true;
        if (editor != null) {
            endText(true);
            releaseCapture();
        }
        stopSensors(); stopPulses();
    }
    public synchronized void resume() {
        paused = false;
        if (motionEnabled && !sampling) startSensors();
    }
    public synchronized void close() {
        detach();
        closed = true; closeDevices();
    }
}
