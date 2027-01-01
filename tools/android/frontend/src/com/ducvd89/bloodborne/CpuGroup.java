package com.ducvd89.bloodborne;

import java.io.BufferedReader;
import java.io.FileReader;

/** Android's group of cores ("cpuset") of a process. The game's process gets the one of the thread that starts it and
 *  keeps it: Android moves the app's own process only. Started before the app was in front, the game stayed in
 *  "background", three slow cores, for the whole session (seen in the Metaphor port: 8 fps). */
final class CpuGroup {
    private CpuGroup() {}
    static final int WAIT_MS=8000;
    interface Source { String read(); }

    /** The group in the text of a /proc/.../cgroup file: "top-app", "background", "" for the root; null: none given. */
    static String of(String cgroup) {
        if (cgroup==null) return null;
        for (String line:cgroup.split("\n")) {
            String[] p=line.split(":",3);
            if (p.length==3 && p[1].equals("cpuset")) return p[2].startsWith("/") ? p[2].substring(1).trim() : p[2].trim();
        }
        return null;
    }
    /** Groups that may be kept to the slow cores. */
    static boolean slow(String group) { return group!=null && (group.endsWith("background") || group.equals("restricted")); }

    /** Waits until this thread's group is a fast one, `limit` ms at most; a line for the log. */
    static String await(Source source,int limit) throws InterruptedException {
        String group=of(source.read());
        int waited=0;
        for (; slow(group) && waited<limit; waited+=50) { Thread.sleep(50); group=of(source.read()); }
        return "Cores: started in Android's group "+(group==null ? "(unknown)" : group.isEmpty() ? "(root)" : group)+
            (waited>0 ? ", after "+waited+" ms" : "")+(slow(group) ? ": slow cores only, restart the game if it is slow" : "");
    }
    static String self() {
        StringBuilder s=new StringBuilder();
        try (BufferedReader r=new BufferedReader(new FileReader("/proc/thread-self/cgroup"))) {
            for (String line; (line=r.readLine())!=null;) s.append(line).append('\n');
        } catch (java.io.IOException e) { return null; }
        return s.toString();
    }
}
