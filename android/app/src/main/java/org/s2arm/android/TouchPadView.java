package org.s2arm.android;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.os.Build;
import android.os.SystemClock;
import android.os.VibrationAttributes;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;

/**
 * Draws TouchPad over the game surface and feeds it the touches. Built in code only (no XML
 * constructor), and a gamepad surface rather than a clickable control: every touch is pad input,
 * so there is no click to report.
 */
@android.annotation.SuppressLint({"ViewConstructor", "ClickableViewAccessibility"})
final class TouchPadView extends View {
    interface Listener {
        void onTouchPad(boolean fromInputEvent);
        /** Exactly four fingers held for MENU_HOLD_MS (the iOS gesture): the in-game touch menu. */
        default void onTouchMenu() { }
    }
    static final long MENU_HOLD_MS = 1500;

    private final TouchPad pad = new TouchPad();
    private final Listener listener;
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint ring = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private int lastButtons;
    private int lastRawButtons;
    private final long[] viewport = new long[8];
    private final GameTouch gameTouch = new GameTouch(this::publishGameTouch);
    private boolean controlsVisible = true;
    private boolean trace;
    private boolean editing;
    private int opacityPercent = 100;
    // The game's touch behaviour (preset "behavior", TouchBehavior); null = none, and none of the code below runs.
    private TouchBehavior behavior;
    private TouchBehavior.PageState pages;
    private boolean running, attached;
    // HUD read-back (behavior.hud): native capture is configured only while it is declared and the pad is on screen.
    private boolean hudOn;
    private int hudSet = -1, hudCount;
    private long hudSeq;
    private boolean hudLogged;
    private java.nio.ByteBuffer hudStrip;
    private android.graphics.Bitmap hudBitmap;
    private final java.util.Map<String, Boolean> iconShown = new java.util.HashMap<>();
    private final Paint iconPaint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final android.graphics.Path iconClip = new android.graphics.Path();
    private final android.graphics.Path radialPath = new android.graphics.Path();
    private final android.graphics.RectF radialRect = new android.graphics.RectF();
    private Vibrator hapticVibrator;
    private boolean hapticVibratorInit;
    private long lastHapticNs;
    private final android.graphics.Rect iconSrc = new android.graphics.Rect();
    private final android.graphics.RectF iconDst = new android.graphics.RectF();
    static final long HUD_POLL_MS = 140;
    static final long HUD_BURST_POLL_MS = 25;
    private static final long HUD_BURST_WINDOW_NS = 600_000_000L;
    private long hudBurstUntilNs;
    private final Runnable hudPoll = this::pollHud;
    private final Runnable padTick = this::padTick;

    int opacityPercent() { return opacityPercent; }
    void setOpacityPercent(int percent) {
        opacityPercent = Math.max(0, Math.min(100, percent));
        invalidate();
    }

    void scaleEditingButtons(double factor) {
        if (!editing) return;
        // Snapshot drags before rebuilding controls; Save/Cancel still own persistence.
        setLayout(pad.editedLayout(TouchLayoutStore.MINE, "My layout").withButtonScale(factor));
    }

    /** Give one key (or the D-pad) its own size / opacity / hidden state; Save / Cancel still own persistence. */
    void styleEditingKey(String id, TouchLayout.KeyStyle style) {
        TouchPad.Control c = editing ? pad.control(id) : null;
        if (c == null) return;
        setLayout(pad.editedLayout(TouchLayoutStore.MINE, "My layout").withKeyStyle(style, TouchPad.keyIds(c)));
    }

    /** Share of a control's colour that shows. The editor leaves the overall setting out and never drops below 20%. */
    private float visibility(TouchPad.Control c) {
        if (!editing) return c.opacity * opacityPercent / 100f;
        return c.hidden ? 0.35f : Math.max(0.2f, c.opacity);
    }

    private static int appearanceColor(int color, float visibility) {
        return (color & 0x00FFFFFF) | (Math.round((color >>> 24) * visibility) << 24);
    }
    private TouchPad.Control dragging;
    private int dragPointer = -1;
    private float dragX, dragY;
    interface EditDragListener { void onEditDrag(boolean dragging); }
    private EditDragListener editDrag = dragging -> { };
    /** The editor bar fades while a control is dragged, so a control can pass under it. */
    void setEditDragListener(EditDragListener listener) { editDrag = listener; }
    private String selected;   // editor: control id of the key whose own look is being adjusted, null = none
    private java.util.function.Consumer<String> editSelect = id -> { };
    /** Told the id of the key (or "DPAD") the player touched in the editor, or null for a stick or empty space. */
    void setEditSelectListener(java.util.function.Consumer<String> listener) { editSelect = listener; }

    private void select(TouchPad.Control c) {
        String id = c == null || c.kind == TouchPad.STICK ? null : c.id;
        if (java.util.Objects.equals(id, selected)) return;
        selected = id;
        editSelect.accept(id);
    }
    private final Runnable menuHold = this::openMenu;
    void setTrace(boolean enabled) {
        trace = enabled;
        TouchInputBridge.touchTrace(enabled);
        pad.setLayoutTrace(enabled ? line -> android.util.Log.i("S2Arm", line) : null);
    }

    boolean gameTouchEnabled() { return gameTouch.enabled(); }
    boolean controlsVisible() { return controlsVisible; }
    void setControlsVisible(boolean visible) {
        if (controlsVisible == visible) return;
        release();
        controlsVisible = visible;
        updateHud();
        invalidate();
    }

    /**
     * The game's touch behaviour (null = none). Call before setLayout: it picks the starting page and starts or
     * stops the HUD read-back. Logs one line so a run shows which behaviour was in force.
     */
    void setBehavior(TouchBehavior next) {
        stopHud();
        lastRawButtons = 0;
        behavior = next;
        pages = next != null && !next.pages.isEmpty() ? new TouchBehavior.PageState(next) : null;
        pad.setBehavior(next);
        pad.setPage(pages != null ? pages.page() : null);
        iconShown.clear();
        if (next != null) android.util.Log.i("S2Arm", "touch behavior: " + next
            + (pages != null ? " page=" + pages.page() + (pages.auto() ? " (auto)" : "") : ""));
        updateHud();
    }

    TouchBehavior behavior() { return behavior; }
    TouchBehavior.PageState pages() { return pages; }

    /** Touch menu: auto -> each page -> auto. */
    void cyclePage() {
        if (pages == null) return;
        pages.cycle();
        showPage("menu");
    }

    private void showPage(String why) {
        boolean now = pad.setPage(pages.page());
        android.util.Log.i("S2Arm", "touch page: " + pages.page() + (pages.auto() ? " (auto, " : " (locked, ") + why
            + (now ? ")" : ", after lift)"));
        if (now) { listener.onTouchPad(false); invalidate(); }
    }

    /** Activity resumed / paused: the HUD read-back only runs while the game is in front (focus loss alone keeps it). */
    void setRunning(boolean resumed) {
        running = resumed;
        updateHud();
    }

    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        attached = true;
        updateHud();
    }

    @Override protected void onDetachedFromWindow() {
        attached = false;
        stopHud();
        removeCallbacks(padTick);
        super.onDetachedFromWindow();
    }

    private void updateHud() {
        TouchBehavior.Hud hud = behavior != null ? behavior.hud : null;
        boolean want = hud != null && running && attached && controlsVisible && !editing && getWidth() > 0 && getHeight() > 0;
        int set = want ? hud.set((double) getWidth() / getHeight()) : -1;
        if (hudOn && (!want || set != hudSet)) stopHud();
        if (!want || hudOn) return;
        hudOn = true; hudSet = set; hudSeq = 0; hudLogged = false;
        hudCount = hud.regionNames.size();
        hudStrip = java.nio.ByteBuffer.allocateDirect(hudCount * hud.tile * hud.tile * 4);
        hudBitmap = android.graphics.Bitmap.createBitmap(hudCount * hud.tile, hud.tile, android.graphics.Bitmap.Config.ARGB_8888);
        NativeBridge.configureHudCapture(true, hud.sets[set], hudCount, hud.tile, hud.strideFrames);
        android.util.Log.i("S2Arm", "touch hud: capture on regions=" + hudCount + " tile=" + hud.tile
            + " stride=" + hud.strideFrames + " set=" + set + " view=" + getWidth() + "x" + getHeight());
        postDelayed(hudPoll, HUD_POLL_MS);
    }

    private void stopHud() {
        removeCallbacks(hudPoll);
        hudBurstUntilNs = 0;
        if (!hudOn) return;
        hudOn = false; hudSet = -1;
        NativeBridge.configureHudCapture(false, null, 0, 0, 0);
        iconShown.clear();
        if (hudBitmap != null) { hudBitmap.recycle(); hudBitmap = null; }
        hudStrip = null;
        android.util.Log.i("S2Arm", "touch hud: capture off");
        invalidate();
    }

    private void pollHud() {
        if (!hudOn) return;
        long seq = NativeBridge.pollHudIcons(hudSeq, hudStrip);
        if (seq != hudSeq) {
            hudSeq = seq;
            TouchBehavior.Hud hud = behavior.hud;
            HudRule.Frame frame = new HudRule.Frame(hudStrip, hudCount, hud.tile);
            if (!hudLogged) { hudLogged = true; android.util.Log.i("S2Arm", "touch hud: first snapshot seq=" + seq); }
            if (pages != null && behavior.autoPage != null) {
                boolean present = behavior.autoPage.when.test(frame);
                if (pages.sample(present) && pages.auto()) showPage("hud");
            }
            for (java.util.Map.Entry<String, TouchBehavior.Icon> e : hud.icons.entrySet())
                iconShown.put(e.getKey(), e.getValue().when == null || e.getValue().when.test(frame));
            hudStrip.rewind();
            hudBitmap.copyPixelsFromBuffer(hudStrip);
            hudStrip.rewind();
            invalidate();
        }
        long delay = HUD_POLL_MS;
        if (hudBurstUntilNs != 0) {
            if (System.nanoTime() - hudBurstUntilNs < 0) delay = HUD_BURST_POLL_MS;
            else hudBurstUntilNs = 0;
        }
        postDelayed(hudPoll, delay);
    }

    /** Short burst of faster HUD read-backs after a page-trigger key release so menu exit snaps back quickly. */
    private void armHudBurst() {
        long until = System.nanoTime() + HUD_BURST_WINDOW_NS;
        hudBurstUntilNs = until == 0 ? 1 : until;
        if (hudOn) {
            removeCallbacks(hudPoll);
            postDelayed(hudPoll, HUD_BURST_POLL_MS);
        }
    }

    /** Minimum press holds and stick pulses end on a timer, not on a touch event: republish when they do. */
    private void schedulePadTick() {
        removeCallbacks(padTick);
        long deadline = pad.deadline();
        if (deadline == 0) return;
        long ms = Math.max(1, (deadline - System.nanoTime() + 999_999) / 1_000_000);
        postDelayed(padTick, ms);
    }

    private void padTick() {
        pad.tick();
        listener.onTouchPad(false);
        invalidate();
        schedulePadTick();
    }

    void setGameTouchEnabled(boolean enabled) {
        release();
        int result = TouchInputBridge.touchEnable(enabled);
        if (result != 0) throw new IllegalStateException("experimental touch unavailable: " + result);
        gameTouch.enable(enabled);
    }

    // A-W6 candidate: Switch touch region, excluding widescreen extensions.
    // Handheld mode only; compositor supplies geometry/rotation, never guessed here.
    // The diagnostic presenter intentionally never calls it.
    void setGameViewport(long generation, long revision, float left, float top, float width, float height) {
        gameTouch.viewport(generation, revision, left, top, width, height);
    }

    void revokeGameViewport() {
        gameTouch.revokeViewport();
        TouchInputBridge.touchViewportRevoke();
    }

    void retireGameViewport() {
        gameTouch.revokeViewport();
        TouchInputBridge.touchViewportRetire();
    }

    private int publishGameTouch(int[] points, int count, int flags, long ns) {
        int result = TouchInputBridge.touchFrame(points, count, flags, ns, viewport[0], viewport[1]);
        if (trace) android.util.Log.i("S2Arm", "touch publish: count=" + count + " flags=" + flags
            + " result=" + result + (count == 0 ? "" : " first=" + points[0] + ":" + points[1] + "," + points[2]));
        // A compositor change raced this event. Native code already cancelled
        // the old contacts; do not publish coordinates from the previous image.
        if (result == -3) return 0;
        return result;
    }

    private void refreshGameViewport() {
        if (!gameTouch.enabled()) return;
        int result = TouchInputBridge.touchViewport(viewport);
        if (trace) android.util.Log.i("S2Arm", "touch viewport: result=" + result + " generation=" + viewport[0]
            + " revision=" + viewport[1] + " rect=" + viewport[2] + "," + viewport[3] + "," + viewport[4] + "," + viewport[5]
            + " buffer=" + viewport[6] + "x" + viewport[7] + " view=" + getWidth() + "x" + getHeight());
        // viewport[6,7] 是发布坐标系 = 画面 surface 的像素尺寸。本 view 铺满整个窗口
        // （虚拟键留在两侧黑边上），画面 surface 在窗口里居中，所以发布的矩形平移
        // 半个边差即本 view 坐标；surface 还没被布进窗口时撤销等下一次。
        long bw = viewport[6], bh = viewport[7];
        if (result == -4 || bw <= 0 || bh <= 0 || bw > getWidth() || bh > getHeight()) {
            gameTouch.revokeViewport();
            return;
        }
        if (result != 0) throw new IllegalStateException("touch viewport unavailable: " + result);
        setGameViewport(viewport[0], viewport[1],
                viewport[2] + (getWidth() - bw) / 2, viewport[3] + (getHeight() - bh) / 2,
                viewport[4], viewport[5]);
    }

    private void movePointer(int id, float x, float y) {
        TouchRouting.move(pad, gameTouch, id, x, y);
    }

    TouchPadView(Context context, Listener listener) {
        super(context);
        this.listener = listener;
        ring.setStyle(Paint.Style.STROKE);
        ring.setStrokeWidth(3 * context.getResources().getDisplayMetrics().density);
        ring.setColor(0x99FFFFFF);
        text.setColor(0xCCFFFFFF);
        text.setTextAlign(Paint.Align.CENTER);
    }

    private int insetLeft, insetTop, insetRight, insetBottom;

    TouchPad pad() { return pad; }

    /** Use a player layout (null = built-in) and lay it out now. */
    void setLayout(TouchLayout layout) {
        pad.setLayout(layout);
        relayout();
    }

    boolean editing() { return editing; }

    /** Drag mode: every control can be moved; nothing reaches the game or the pad's input state. */
    void beginEditing() {
        release();
        editing = true;
        pad.setEditing(true);
        if (pages != null) pad.setPage(null);   // the editor moves the player's own layout, every control shown
        relayout();   // hidden keys come back so they can be shown again
        updateHud();
        invalidate();
    }

    /** Leave drag mode; the caller saves pad().editedLayout(...) first, or drops the drags with setLayout. */
    void endEditing() {
        editing = false;
        pad.setEditing(false);
        selected = null;
        dragging = null;
        dragPointer = -1;
        if (pages != null) pad.setPage(pages.page());
        relayout();
        updateHud();
    }

    /** System bars / cutouts: keep the controls out from under them. */
    void setInsets(int left, int top, int right, int bottom) {
        insetLeft = left; insetTop = top; insetRight = right; insetBottom = bottom;
        relayout();
    }

    @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) { relayout(); updateHud(); }

    private void relayout() {
        dragging = null;   // layout() rebuilds the controls; an editor drag restarts from the new places
        dragPointer = -1;
        if (getWidth() == 0 || getHeight() == 0) return;
        pad.cancel();
        revokeGameViewport();
        pad.layout(insetLeft, insetTop, getWidth() - insetLeft - insetRight, getHeight() - insetTop - insetBottom);
        listener.onTouchPad(false);
        invalidate();
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        if (editing) return handleEditEvent(e);
        watchMenuHold(e);
        try {
            return handleTouchEvent(e);
        } catch (IllegalArgumentException | IllegalStateException error) {
            // Invalid/overflowing contacts or a failed JNI publisher cancel the
            // experiment; they must not crash the Activity or leave controls held.
            gameTouch.enable(false);
            TouchInputBridge.touchEnable(false);
            release();
            android.util.Log.e("S2Arm", "Experimental touch disabled: " + error.getMessage());
            return true;
        }
    }

    private boolean handleTouchEvent(MotionEvent e) {
        refreshGameViewport();
        int index = e.getActionIndex();
        // Pointer transitions also carry updated positions of the other contacts.
        if (gameTouch.enabled() && e.getActionMasked() != MotionEvent.ACTION_MOVE)
            for (int i = 0; i < e.getPointerCount(); i++)
                if (gameTouch.owns(e.getPointerId(i)))
                    gameTouch.move(e.getPointerId(i), e.getX(i), e.getY(i));
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
                TouchRouting.down(pad, gameTouch, controlsVisible,
                        e.getPointerId(index), e.getX(index), e.getY(index));
                break;
            case MotionEvent.ACTION_MOVE:
                for (int h = 0; gameTouch.enabled() && h < e.getHistorySize(); h++) {
                    for (int i = 0; i < e.getPointerCount(); i++)
                        movePointer(e.getPointerId(i), e.getHistoricalX(i, h), e.getHistoricalY(i, h));
                    gameTouch.publish(e.getHistoricalEventTime(h) * 1_000_000L);
                }
                for (int i = 0; i < e.getPointerCount(); i++) movePointer(e.getPointerId(i), e.getX(i), e.getY(i));
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                TouchRouting.up(pad, gameTouch, e.getPointerId(index));
                break;
            case MotionEvent.ACTION_CANCEL:
                android.util.Log.i("S2Arm", "touch MotionEvent ACTION_CANCEL");
                release();
                return true;
            default:
                return true;
        }
        gameTouch.publish(e.getEventTime() * 1_000_000L);
        int rawNow = pad.rawButtons();
        int rawReleased = lastRawButtons & ~rawNow;
        lastRawButtons = rawNow;
        if (rawReleased != 0 && pages != null && behavior != null && behavior.autoPage != null && pages.auto()) {
            if (pages.onKeysReleased(rawReleased)) showPage("key");
            if ((rawReleased & (behavior.autoPage.leaveKeyMask | behavior.autoPage.enterKeyMask)) != 0) armHudBurst();
        }
        int pressed = pad.buttons() & ~lastButtons;
        if (pad.consumeRadialHapticTick()) {
            triggerMicroHaptic(0.38f, 22_000_000L);
        } else if (pressed != 0) {
            performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
        }
        lastButtons = pad.buttons();
        listener.onTouchPad(true);
        if (behavior != null) schedulePadTick();
        invalidate();
        return true;
    }

    private void openMenu() {
        // The four fingers may be on the game (passthrough): lift them there before the menu opens.
        release();
        listener.onTouchMenu();
    }

    private void watchMenuHold(MotionEvent e) {
        int action = e.getActionMasked();
        int down = e.getPointerCount() - (action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_UP ? 1 : 0);
        if (action == MotionEvent.ACTION_POINTER_DOWN && down == 4) postDelayed(menuHold, MENU_HOLD_MS);
        else if (down != 4 || action == MotionEvent.ACTION_CANCEL) removeCallbacks(menuHold);
    }

    private boolean handleEditEvent(MotionEvent e) {
        int index = e.getActionIndex();
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
                if (dragging != null) break;   // one control at a time
                dragging = pad.controlAt(e.getX(index), e.getY(index));
                select(dragging);
                if (dragging == null) break;
                dragPointer = e.getPointerId(index);
                dragX = dragging.x - e.getX(index); dragY = dragging.y - e.getY(index);
                editDrag.onEditDrag(true);
                performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
                break;
            case MotionEvent.ACTION_MOVE: {
                int i = dragging == null ? -1 : e.findPointerIndex(dragPointer);
                if (i >= 0) pad.moveControl(dragging, e.getX(i) + dragX, e.getY(i) + dragY);
                break;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                if (e.getPointerId(index) == dragPointer) { dragging = null; dragPointer = -1; editDrag.onEditDrag(false); }
                break;
            case MotionEvent.ACTION_CANCEL:
                dragging = null; dragPointer = -1;
                editDrag.onEditDrag(false);
                break;
            default:
                break;
        }
        invalidate();
        return true;
    }

    /** Lifted fingers we never saw (focus loss, pause): release everything. */
    void release() {
        removeCallbacks(menuHold);
        removeCallbacks(padTick);
        pad.cancel();
        gameTouch.cancel();
        lastButtons = 0;
        lastRawButtons = 0;
        listener.onTouchPad(false);
        invalidate();
    }

    /** The key's HUD tile (behavior.hud.icons) inside its frame, at the controls' opacity; false = none to draw. */
    private boolean drawIcon(Canvas canvas, TouchPad.Control c) {
        if (hudBitmap == null || editing || !Boolean.TRUE.equals(iconShown.get(c.id))) return false;
        TouchBehavior.Icon icon = behavior.hud.icons.get(c.id);
        int tile = behavior.hud.tile;
        iconSrc.set(icon.region * tile, 0, (icon.region + 1) * tile, tile);
        float inset = 0.12f * Math.min(c.halfWidth, c.halfHeight);
        iconDst.set(c.x - c.halfWidth + inset, c.y - c.halfHeight + inset, c.x + c.halfWidth - inset, c.y + c.halfHeight - inset);
        float corner = Math.max(0, c.corner - inset);
        iconClip.reset();
        iconClip.addRoundRect(iconDst, corner, corner, android.graphics.Path.Direction.CW);
        iconPaint.setAlpha(Math.round(255 * visibility(c)));
        canvas.save();
        canvas.clipPath(iconClip);
        canvas.drawBitmap(hudBitmap, iconSrc, iconDst, iconPaint);
        canvas.restore();
        return true;
    }

    private void triggerMicroHaptic(float scale, long minIntervalNs) {
        long nowNs = SystemClock.elapsedRealtimeNanos();
        if (lastHapticNs != 0L && (nowNs - lastHapticNs) < minIntervalNs) return;
        lastHapticNs = nowNs;
        if (!hapticVibratorInit) {
            hapticVibratorInit = true;
            try {
                Context ctx = getContext();
                if (Build.VERSION.SDK_INT >= 31) {
                    VibratorManager vm = (VibratorManager) ctx.getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
                    if (vm != null) hapticVibrator = vm.getDefaultVibrator();
                } else {
                    hapticVibrator = (Vibrator) ctx.getSystemService(Context.VIBRATOR_SERVICE);
                }
                if (hapticVibrator != null && !hapticVibrator.hasVibrator()) hapticVibrator = null;
            } catch (Throwable ignored) {
                hapticVibrator = null;
            }
        }
        if (hapticVibrator != null) {
            try {
                VibrationEffect effect;
                if (Build.VERSION.SDK_INT >= 30
                        && hapticVibrator.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_TICK)) {
                    effect = VibrationEffect.startComposition()
                            .addPrimitive(VibrationEffect.Composition.PRIMITIVE_TICK, scale)
                            .compose();
                } else {
                    effect = VibrationEffect.createPredefined(VibrationEffect.EFFECT_TICK);
                }
                if (Build.VERSION.SDK_INT >= 33) {
                    hapticVibrator.vibrate(effect, new VibrationAttributes.Builder()
                            .setUsage(VibrationAttributes.USAGE_TOUCH).build());
                } else {
                    hapticVibrator.vibrate(effect);
                }
                return;
            } catch (Throwable ignored) {
                // Fall back to standard View haptic tick
            }
        }
        performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK);
    }

    private static float positiveWrap2Pi(float a) {
        float twoPi = (float) (Math.PI * 2.0);
        while (a < 0f) a += twoPi;
        while (a >= twoPi) a -= twoPi;
        return a;
    }

    /** Ultra-transparent borderless pie slices cut from center: uniform faint unselected tint, slightly deeper active wedge. */
    private void drawRadialWheel(Canvas canvas, TouchPad.Control c, float shown) {
        int n = c.radialCount();
        if (n < 2) return;
        radialRect.set(c.x - c.radius, c.y - c.radius, c.x + c.radius, c.y + c.radius);
        int active = c.radialActiveSector();
        float gapDeg = n >= 14 ? 0.75f : 0.95f;
        for (int i = 0; i < n; i++) {
            float ang = c.radialAngleRad(i);
            float prev = c.radialAngleRad((i + n - 1) % n);
            float next = c.radialAngleRad((i + 1) % n);
            float halfPrev = positiveWrap2Pi(ang - prev) * 0.5f;
            float halfNext = positiveWrap2Pi(next - ang) * 0.5f;
            float startDeg = -(float) Math.toDegrees(ang + halfNext) + gapDeg * 0.5f;
            float sweepDeg = (float) Math.toDegrees(halfPrev + halfNext) - gapDeg;
            if (sweepDeg <= 0.5f) continue;
            radialPath.reset();
            radialPath.moveTo(c.x, c.y);
            radialPath.arcTo(radialRect, startDeg, sweepDeg, false);
            radialPath.close();
            int baseColor = (i == active) ? (c.pressed ? 0x52FACD5C : 0x3DFACD5C) : 0x13F2EBD9;
            fill.setColor(appearanceColor(baseColor, shown));
            canvas.drawPath(radialPath, fill);
        }
    }

    @Override protected void onDraw(Canvas canvas) {
        if (!controlsVisible && !editing) return;
        if (editing) canvas.drawColor(0x66000000);   // the game dims; every control can be dragged
        for (TouchPad.Control c : pad.controls()) {
            float shown = visibility(c);
            boolean picked = editing && (c == dragging || c.id.equals(selected));
            ring.setColor(appearanceColor(0x99FFFFFF, shown));
            text.setColor(appearanceColor(0xCCFFFFFF, shown));
            fill.setColor(appearanceColor(editing ? (picked ? 0x8800C8FF : 0x40FFFFFF) : c.pressed ? 0x66FFFFFF : 0x26FFFFFF, shown));
            if (c.kind == TouchPad.STICK && c.radialCount() >= 2 && !editing) {
                drawRadialWheel(canvas, c, shown);
                continue;
            }
            if (c.kind == TouchPad.BUTTON) {
                // F01 key frame; a round key (corner == half side) draws the same disc as before.
                canvas.drawRoundRect(c.x - c.halfWidth, c.y - c.halfHeight, c.x + c.halfWidth, c.y + c.halfHeight,
                        c.corner, c.corner, fill);
                canvas.drawRoundRect(c.x - c.halfWidth, c.y - c.halfHeight, c.x + c.halfWidth, c.y + c.halfHeight,
                        c.corner, c.corner, ring);
            } else {
                canvas.drawCircle(c.x, c.y, c.radius, fill);
                canvas.drawCircle(c.x, c.y, c.radius, ring);
            }
            if (c.kind == TouchPad.STICK) {
                fill.setColor(appearanceColor(c.pressed ? 0xAAFFFFFF : 0x55FFFFFF, shown));
                canvas.drawCircle(c.x + c.knobX * c.radius, c.y + c.knobY * c.radius, c.radius * 0.45f, fill);
            } else if (c.kind == TouchPad.DPAD) {
                float a = c.radius * 0.55f;
                text.setTextSize(c.radius * 0.45f);
                canvas.drawText("▲", c.x, c.y - a + text.getTextSize() / 3, text);
                canvas.drawText("▼", c.x, c.y + a + text.getTextSize() / 3, text);
                canvas.drawText("◀", c.x - a, c.y + text.getTextSize() / 3, text);
                canvas.drawText("▶", c.x + a, c.y + text.getTextSize() / 3, text);
            } else if (!drawIcon(canvas, c)) {
                text.setTextSize(Math.min(c.halfWidth, c.halfHeight) * 0.8f);
                canvas.drawText(c.label, c.x, c.y + text.getTextSize() / 3, text);
            }
        }
    }
}
