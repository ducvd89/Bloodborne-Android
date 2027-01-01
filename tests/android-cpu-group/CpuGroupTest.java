// SPDX-License-Identifier: GPL-2.0-or-later
package com.ducvd89.bloodborne;

/** CpuGroup.java: Android's group of cores read from a cgroup file, and the wait for a fast one. */
public final class CpuGroupTest {
    private static void check(boolean ok,String what) { if (!ok) throw new AssertionError(what); }
    public static void main(String[] args) throws Exception {
        String slow="4:memory:/\n3:cpuset:/background\n2:cpu:/background\n0::/uid_1/pid_2\n", fast=slow.replace("/background","/top-app");
        check("background".equals(CpuGroup.of(slow)) && "top-app".equals(CpuGroup.of(fast)) && "".equals(CpuGroup.of("3:cpuset:/\n"))
            && CpuGroup.of("0::/x\n")==null && CpuGroup.of(null)==null,"the group of cores is read");
        check(CpuGroup.slow("background") && CpuGroup.slow("system-background") && CpuGroup.slow("restricted") && !CpuGroup.slow("top-app")
            && !CpuGroup.slow("foreground") && !CpuGroup.slow("") && !CpuGroup.slow(null),"slow groups");
        int[] reads={0};
        String line=CpuGroup.await(() -> ++reads[0]<4 ? slow : fast,8000);
        check(reads[0]==4 && line.contains("top-app, after 150 ms") && !line.contains("slow"),"waits for the fast cores: "+line);
        line=CpuGroup.await(() -> slow,100);
        check(line.contains("background") && line.contains("slow cores only"),"starts all the same in the end: "+line);
        check(CpuGroup.await(() -> null,8000).contains("(unknown)"),"no wait where the group cannot be read");
        System.out.println("PASS");
    }
}
