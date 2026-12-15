package com.ducvd89.bloodborne;

import android.os.Handler;
import android.os.Looper;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.Map;
import java.util.Set;

/** Android gamepad events -> bbport's atomic pad-state file, without /dev/input permissions. */
final class PadBridge {
    private final File state;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Set<String> keys = new LinkedHashSet<>();
    private final Set<String> virtualKeys = new LinkedHashSet<>();
    private int lx=128, ly=128, rx=128, ry=128, l2, r2, hatX, hatY;
    private int virtualLx=128, virtualLy=128, virtualRx=128, virtualRy=128, virtualL2, virtualR2;
    private boolean virtualLeftActive, virtualRightActive;
    private boolean queued;
    /** Buttons still held from before the last reset (the drawer, the text dialog, focus loss): kept out of the game until
     *  released, so the press that closed the drawer or the dialog is not a new press in the game (Android repeats a held
     *  key's ACTION_DOWN). The analog triggers likewise until they are let go. (upstream 0.8, from deadinside28/bloodborne_pc
     *  7b91c04 by deadinside; based on bloodborne-mac/bloodborne-runtime@a4a82dc by Pablo Souza, GPL-2.0-or-later) */
    private boolean maskL2, maskR2, maskHat;
    /** The pad's own trigger and hat values, before the masks. */
    private int rawL2, rawR2, rawHatX, rawHatY;
    /** The 16 button names, in the order the remap menu lists them. */
    static final String[] BUTTONS={"cross","circle","square","triangle","l1","r1","l2","r2","l3","r3","options","touchpad","up","down","left","right"};
    private static final int TRIGGER_PRESS=64;
    /** Physical name -> target name (a BUTTONS name or "none"); a missing name is itself. Physical pad only. */
    private Map<String,String> remap=new HashMap<>();

    PadBridge(File state) { this.state=state; reset(); }

    /** "cross=circle,circle=none" -> map; unknown names are dropped, identity entries too. */
    static Map<String,String> parse(String text) {
        Map<String,String> map=new LinkedHashMap<>();
        if (text==null) return map;
        for (String part:text.split(",")) {
            String[] kv=part.split("=");
            if (kv.length==2 && valid(kv[0],false) && valid(kv[1],true) && !kv[0].equals(kv[1])) map.put(kv[0],kv[1]);
        }
        return map;
    }
    static String format(Map<String,String> map) {
        StringBuilder text=new StringBuilder();
        for (String b:BUTTONS) {
            String t=map.get(b);
            if (t!=null && !t.equals(b)) text.append(text.length()>0 ? "," : "").append(b).append('=').append(t);
        }
        return text.toString();
    }
    private static boolean valid(String name,boolean none) {
        if (none && name.equals("none")) return true;
        for (String b:BUTTONS) if (b.equals(name)) return true;
        return false;
    }

    /** Applies at once: the physical state is kept as it is and mapped on every write, so nothing stays pressed. */
    void remap(Map<String,String> map) { remap=new HashMap<>(map); write(); }

    private String name(KeyEvent e) {
        // Thor's Linux scancodes were verified against its printed Nintendo positions.
        switch (e.getScanCode()) {
            case 304: return "cross"; case 305: return "circle";
            case 307: return "square"; case 308: return "triangle";
            case 310: return "l1"; case 311: return "r1";
            case 312: return "l2"; case 313: return "r2";
            case 314: return "touchpad"; case 315: return "options";
            case 317: return "l3"; case 318: return "r3";
        }
        switch (e.getKeyCode()) {
            case KeyEvent.KEYCODE_BUTTON_A: return "cross";
            case KeyEvent.KEYCODE_BUTTON_B: return "circle";
            case KeyEvent.KEYCODE_BUTTON_X: return "square";
            case KeyEvent.KEYCODE_BUTTON_Y: return "triangle";
            case KeyEvent.KEYCODE_BUTTON_L1: return "l1";
            case KeyEvent.KEYCODE_BUTTON_R1: return "r1";
            case KeyEvent.KEYCODE_BUTTON_L2: return "l2";
            case KeyEvent.KEYCODE_BUTTON_R2: return "r2";
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return "l3";
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return "r3";
            case KeyEvent.KEYCODE_BUTTON_START: return "options";
            case KeyEvent.KEYCODE_BUTTON_SELECT: return "touchpad";
            case KeyEvent.KEYCODE_DPAD_UP: return "up";
            case KeyEvent.KEYCODE_DPAD_DOWN: return "down";
            case KeyEvent.KEYCODE_DPAD_LEFT: return "left";
            case KeyEvent.KEYCODE_DPAD_RIGHT: return "right";
            default: return null;
        }
    }

    boolean key(KeyEvent e) {
        String name=name(e);
        if (name==null) return false;
        // A repeat of a key whose first press this bridge did not see (it was down at the last reset): held from the
        // drawer or the dialog, it stays out of the game until it is released.
        if (e.getAction()==KeyEvent.ACTION_DOWN && e.getRepeatCount()>0 && !keys.contains(name)) return true;
        if (e.getAction()==KeyEvent.ACTION_DOWN) keys.add(name);
        else if (e.getAction()==KeyEvent.ACTION_UP) keys.remove(name);
        // Publish button transitions immediately; the runtime samples at 20 ms intervals.
        write();
        return true;
    }

    boolean motion(MotionEvent e) {
        if (!e.isFromSource(InputDevice.SOURCE_JOYSTICK)) return false;
        int[] left=sticks(e.getAxisValue(MotionEvent.AXIS_X),e.getAxisValue(MotionEvent.AXIS_Y));
        int[] right=sticks(e.getAxisValue(MotionEvent.AXIS_Z),e.getAxisValue(MotionEvent.AXIS_RZ));
        lx=left[0]; ly=left[1]; rx=right[0]; ry=right[1];
        rawL2=trigger(Math.max(e.getAxisValue(MotionEvent.AXIS_LTRIGGER),e.getAxisValue(MotionEvent.AXIS_BRAKE)));
        rawR2=trigger(Math.max(e.getAxisValue(MotionEvent.AXIS_RTRIGGER),e.getAxisValue(MotionEvent.AXIS_GAS)));
        rawHatX=Math.round(e.getAxisValue(MotionEvent.AXIS_HAT_X));
        rawHatY=Math.round(e.getAxisValue(MotionEvent.AXIS_HAT_Y));
        // A trigger or d-pad (hat) held through the last reset counts again once it is let go (as the buttons, key()).
        if (maskL2 && rawL2<TRIGGER_RELEASED) maskL2=false;
        if (maskR2 && rawR2<TRIGGER_RELEASED) maskR2=false;
        if (maskHat && rawHatX==0 && rawHatY==0) maskHat=false;
        l2=maskL2 ? 0 : rawL2; r2=maskR2 ? 0 : rawR2;
        hatX=maskHat ? 0 : rawHatX; hatY=maskHat ? 0 : rawHatY;
        if (!queued) { queued=true; handler.postDelayed(() -> { queued=false; write(); },8); }
        return true;
    }

    private static final float DEAD_ZONE=0.06f;
    /** Below this a trigger held through a reset counts as let go. */
    private static final int TRIGGER_RELEASED=8;
    /** Both axes of one stick through a round dead zone: the stick's length, not each axis, is held to
     *  [DEAD_ZONE, 1] and mapped from 0 at its edge, keeping the direction, so a push near one axis keeps its small part of
     *  the other one (per axis it was dropped). The PS4's 0..255 per axis is a square: a diagonal push's corner stops at
     *  it. (upstream 0.8, from deadinside28/bloodborne_pc 7b91c04 by deadinside, the idea from ayozetr/bloodborne_linux@
     *  a0f120f5; upstream's BB_PAD_DEADZONE_RADIAL=0 applies to the runtime's own SDL pads, not to this bridge) */
    static int[] sticks(float x,float y) {
        double length=Math.hypot(x,y);
        if (!(length>DEAD_ZONE)) return new int[]{128,128};
        double reach=(length-DEAD_ZONE)/(1.0-DEAD_ZONE);
        double widest=Math.max(Math.abs(x),Math.abs(y));
        if (reach*widest>length) reach=length/widest;
        double scale=reach/length;
        return new int[]{axis(x*scale),axis(y*scale)};
    }
    private static int axis(double v) { return (int)Math.max(0,Math.min(255,Math.round((v+1)*127.5))); }
    private static int trigger(float v) { return Math.max(0,Math.min(255,Math.round(v*255))); }

    void virtual(Set<String> buttons, int leftX, int leftY, int rightX, int rightY,
                 boolean leftActive, boolean rightActive, int leftTrigger, int rightTrigger) {
        virtualKeys.clear(); virtualKeys.addAll(buttons);
        virtualLx=leftX; virtualLy=leftY; virtualRx=rightX; virtualRy=rightY;
        virtualLeftActive=leftActive; virtualRightActive=rightActive;
        virtualL2=leftTrigger; virtualR2=rightTrigger;
        write();
    }

    void reset() {
        keys.clear(); lx=ly=rx=ry=128; l2=r2=hatX=hatY=0;
        maskL2=rawL2>=TRIGGER_RELEASED; maskR2=rawR2>=TRIGGER_RELEASED; maskHat=rawHatX!=0 || rawHatY!=0;
        virtualKeys.clear(); virtualLx=virtualLy=virtualRx=virtualRy=128;
        virtualL2=virtualR2=0; virtualLeftActive=virtualRightActive=false;
        write();
    }

    private String target(String from) { String to=remap.get(from); return to==null ? from : to; }
    /** A held physical button: its target is pressed; a trigger target (not the button's own) is held at 255. */
    private void button(Set<String> out,int[] trigger,String from) {
        String to=target(from);
        if (to.equals("none")) return;
        if ((to.equals("l2") || to.equals("r2")) && !to.equals(from)) fire(trigger,to,255);
        else out.add(to);
    }
    /** A physical trigger's analog value: kept on a trigger target, else the target button is pressed from TRIGGER_PRESS. */
    private void analog(Set<String> out,int[] trigger,String from,int value) {
        String to=target(from);
        if (value<=0 || to.equals("none")) return;
        if (to.equals("l2") || to.equals("r2")) fire(trigger,to,value);
        else if (value>=TRIGGER_PRESS) out.add(to);
    }
    private static void fire(int[] trigger,String to,int value) { int i=to.equals("l2") ? 0 : 1; trigger[i]=Math.max(trigger[i],value); }

    private void write() {
        StringBuilder text=new StringBuilder();
        Set<String> all=new LinkedHashSet<>();
        int[] trigger={0,0}; // left and right trigger values from the physical pad, after mapping
        for (String key:keys) button(all,trigger,key);
        if (hatX<0) button(all,trigger,"left"); if (hatX>0) button(all,trigger,"right");
        if (hatY<0) button(all,trigger,"up"); if (hatY>0) button(all,trigger,"down");
        analog(all,trigger,"l2",l2); analog(all,trigger,"r2",r2);
        all.addAll(virtualKeys);
        int leftTrigger=Math.max(trigger[0],virtualL2), rightTrigger=Math.max(trigger[1],virtualR2);
        for (String key:all) {
            if ((key.equals("l2") && leftTrigger>0) || (key.equals("r2") && rightTrigger>0)) continue;
            text.append(key).append(' ');
        }
        text.append("lx=").append(virtualLeftActive ? virtualLx : lx)
            .append(" ly=").append(virtualLeftActive ? virtualLy : ly)
            .append(" rx=").append(virtualRightActive ? virtualRx : rx)
            .append(" ry=").append(virtualRightActive ? virtualRy : ry)
            .append(" l2=").append(leftTrigger).append(" r2=").append(rightTrigger).append('\n');
        File temp=new File(state.getPath()+".tmp");
        try {
            state.getParentFile().mkdirs();
            try (FileOutputStream out=new FileOutputStream(temp)) {
                out.write(text.toString().getBytes(StandardCharsets.US_ASCII));
            }
            if (!temp.renameTo(state)) throw new java.io.IOException("Cannot publish controller state");
        } catch (java.io.IOException ex) { android.util.Log.e("Bloodborne", "Controller bridge",ex); }
    }
}
