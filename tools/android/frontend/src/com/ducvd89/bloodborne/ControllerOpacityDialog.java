package com.ducvd89.bloodborne;

import android.app.Activity;
import android.app.AlertDialog;
import android.view.KeyEvent;
import android.view.Window;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.TextView;

/** The on-screen controller's opacity: a slider over the undimmed game, with the controller shown behind it (also when it
 *  is off or the game is paused) and following the slider. Saved at once (TouchControllerOverlay.setOpacity). */
final class ControllerOpacityDialog {
    private static final int MIN=TouchControllerOverlay.OPACITY_MIN, MAX=TouchControllerOverlay.OPACITY_MAX, STEP=5;
    private final Activity activity;
    private final TouchControllerOverlay overlay;
    private final Runnable closed;

    ControllerOpacityDialog(Activity activity,TouchControllerOverlay overlay,Runnable closed) {
        this.activity=activity; this.overlay=overlay; this.closed=closed;
    }
    private int dp(float n) { return Math.round(n*activity.getResources().getDisplayMetrics().density); }
    private static String label(int percent) { return "Opacity: "+percent+" %"; }

    void show() {
        LinearLayout box=new LinearLayout(activity); box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(24),dp(8),dp(24),dp(4));
        final TextView value=new TextView(activity); value.setTextSize(15); value.setText(label(overlay.opacity()));
        box.addView(value);
        final SeekBar bar=new SeekBar(activity);
        bar.setMax((MAX-MIN)/STEP); bar.setProgress((overlay.opacity()-MIN)/STEP);
        bar.setKeyProgressIncrement(1);
        bar.setPadding(bar.getPaddingLeft(),dp(12),bar.getPaddingRight(),dp(12));
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar b,int progress,boolean user) {
                overlay.setOpacity(MIN+progress*STEP); value.setText(label(overlay.opacity()));
            }
            @Override public void onStartTrackingTouch(SeekBar b) {}
            @Override public void onStopTrackingTouch(SeekBar b) {}
        });
        box.addView(bar,new LinearLayout.LayoutParams(-1,-2));
        TextView note=new TextView(activity); note.setTextSize(13); note.setAlpha(0.7f);
        note.setText("Faint buttons still work. The layout editor shows them in full.");
        box.addView(note);

        final AlertDialog dialog=new AlertDialog.Builder(activity).setTitle("Controller opacity").setView(box)
            .setNeutralButton("Reset to default",null).setPositiveButton("Close",null).create();
        // A gamepad: B closes, A taps the focused button, left and right move the slider.
        dialog.setOnKeyListener((d,code,e) -> {
            if (code==KeyEvent.KEYCODE_BUTTON_B || e.getScanCode()==305) {
                if (e.getAction()==KeyEvent.ACTION_UP) dialog.dismiss();
                return true;
            }
            if (code==KeyEvent.KEYCODE_BUTTON_A || e.getScanCode()==304) {
                android.view.View f=dialog.getCurrentFocus();
                if (e.getAction()==KeyEvent.ACTION_UP && f!=null) f.performClick();
                return true;
            }
            return false;
        });
        dialog.setOnDismissListener(d -> closed.run());
        dialog.show();
        Window window=dialog.getWindow();
        if (window!=null) {
            window.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND); // the controller is judged against the game
            int screen=activity.getResources().getDisplayMetrics().widthPixels;
            window.setLayout(Math.min(dp(380),Math.round(screen*0.9f)),WindowManager.LayoutParams.WRAP_CONTENT);
        }
        Button reset=dialog.getButton(AlertDialog.BUTTON_NEUTRAL);
        reset.setAllCaps(false);
        reset.setOnClickListener(v -> bar.setProgress((MAX-MIN)/STEP)); // the dialog stays open
        bar.requestFocus();
    }
}
