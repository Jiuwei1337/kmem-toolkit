package com.kmem.toolkit;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public class RootBridge {
    private static final String MARKER = "__KMEM_CMD_DONE__";
    public static final String HELPER_PATH = "/data/1/kmem_helper";
    public static final String LKM_PATH = "/data/1/uid_speed.ko";
    public static final String DRV_PATH = "/data/1/kmem_drv.ko";
    public static final String TABLES_DIR = "/data/1/tables";

    private Process suProc;
    private BufferedWriter suIn;
    private BufferedReader suOut;
    private volatile String lastError = "";

    private Process helperProc;
    private BufferedWriter helperIn;
    private BufferedReader helperOut;
    private final Object helperLock = new Object();

    private int resolvedUid = -1;
    private String resolvedPkg = "";

    public String getLastError() {
        return lastError;
    }

    public static class Status {
        public boolean rootOk;
        public boolean helperReady;
        public boolean drvLoaded;
        public boolean lkmLoaded;
        public boolean enabled;
        public boolean softOff;
        public int uid;
        public int scaleMilli = 1000;
        public boolean scaleRealtime;
        public boolean trapCntvct = true;
        public boolean scaleSleep = true;
        public long totalJumpMs;
        public long monoOffsetMs;
        public long hitsGettime;
        public long hitsSleep;
        public long hitsVdso;
        public long hitsCntvct;
        public String targetPkg = "";
    }

    public static class CmdResult {
        public int exitCode;
        public String output;
    }

    public static class FgApp {
        public String pkg;
        public int uid;
        public int pid;
    }

    private synchronized boolean ensureSu() {
        if (suProc != null) {
            try {
                suProc.exitValue();
                closeSu();
            } catch (IllegalThreadStateException alive) {
                return true;
            }
        }
        StringBuilder errs = new StringBuilder();
        String[] candidates = new String[]{"/system/bin/su", "su"};
        for (String suBin : candidates) {
            try {
                suProc = new ProcessBuilder(suBin).redirectErrorStream(true).start();
                suIn = new BufferedWriter(new OutputStreamWriter(suProc.getOutputStream(), "UTF-8"));
                suOut = new BufferedReader(new InputStreamReader(suProc.getInputStream(), "UTF-8"));
                CmdResult r = execLocked("id -u");
                if (r.exitCode == 0 && r.output.trim().equals("0")) {
                    lastError = "";
                    return true;
                }
                if (errs.length() > 0) errs.append("; ");
                errs.append(suBin).append(": exit=").append(r.exitCode).append(" out=").append(r.output.trim());
            } catch (Throwable t) {
                if (errs.length() > 0) errs.append("; ");
                errs.append(suBin).append(": ").append(t.getClass().getSimpleName()).append(": ").append(t.getMessage());
            }
            closeSu();
        }
        lastError = errs.toString();
        return false;
    }

    private CmdResult execLocked(String cmd) {
        CmdResult res = new CmdResult();
        res.exitCode = -1;
        res.output = "";
        if (suIn == null || suOut == null) return res;
        try {
            suIn.write(cmd + "\n");
            suIn.write("echo " + MARKER + "$?\n");
            suIn.flush();
            StringBuilder sb = new StringBuilder();
            String line;
            while ((line = suOut.readLine()) != null) {
                if (line.startsWith(MARKER)) {
                    try {
                        res.exitCode = Integer.parseInt(line.substring(MARKER.length()).trim());
                    } catch (NumberFormatException e) {
                        res.exitCode = 1;
                    }
                    break;
                }
                if (sb.length() > 0) sb.append('\n');
                sb.append(line);
            }
            res.output = sb.toString();
        } catch (Throwable t) {
            closeSu();
        }
        return res;
    }

    public synchronized CmdResult exec(String cmd) {
        if (!ensureSu()) {
            CmdResult r = new CmdResult();
            r.exitCode = -1;
            r.output = (lastError != null && !lastError.isEmpty()) ? ("NO_ROOT (" + lastError + ")") : "NO_ROOT";
            return r;
        }
        return execLocked(cmd);
    }

    public synchronized void closeSu() {
        try { if (suIn != null) suIn.close(); } catch (Throwable ignored) {}
        try { if (suOut != null) suOut.close(); } catch (Throwable ignored) {}
        try { if (suProc != null) suProc.destroy(); } catch (Throwable ignored) {}
        suIn = null;
        suOut = null;
        suProc = null;
    }

    public boolean ensureHelper() {
        synchronized (helperLock) {
            if (helperProc != null) {
                try {
                    helperProc.exitValue();
                    closeHelperLocked();
                } catch (IllegalThreadStateException alive) {
                    return true;
                }
            }
            String[] suBins = new String[]{"/system/bin/su", "su"};
            for (String suBin : suBins) {
                try {
                    helperProc = new ProcessBuilder(suBin, "-c", HELPER_PATH + " --pipe")
                            .redirectErrorStream(true).start();
                    helperIn = new BufferedWriter(new OutputStreamWriter(helperProc.getOutputStream(), "UTF-8"));
                    helperOut = new BufferedReader(new InputStreamReader(helperProc.getInputStream(), "UTF-8"));
                    String pong = sendHelperCmdLocked("PING");
                    if (pong.startsWith("OK PONG")) {
                        return true;
                    }
                } catch (Throwable ignored) {}
                closeHelperLocked();
            }
            return false;
        }
    }

    public String sendHelperCmd(String cmd) {
        synchronized (helperLock) {
            if (!ensureHelper()) {
                return "ERR kmem_helper unavailable (" + HELPER_PATH + ")";
            }
            return sendHelperCmdLocked(cmd);
        }
    }

    private String sendHelperCmdLocked(String cmd) {
        if (helperIn == null || helperOut == null) return "ERR helper closed";
        try {
            helperIn.write(cmd + "\n");
            helperIn.flush();
            StringBuilder sb = new StringBuilder();
            String line;
            while ((line = helperOut.readLine()) != null) {
                if ("END".equals(line)) break;
                if (sb.length() > 0) sb.append('\n');
                sb.append(line);
            }
            return sb.toString();
        } catch (Throwable t) {
            closeHelperLocked();
            return "ERR pipe: " + t.getMessage();
        }
    }

    private void closeHelperLocked() {
        try { if (helperIn != null) helperIn.close(); } catch (Throwable ignored) {}
        try { if (helperOut != null) helperOut.close(); } catch (Throwable ignored) {}
        try { if (helperProc != null) helperProc.destroyForcibly(); } catch (Throwable ignored) {}
        helperIn = null;
        helperOut = null;
        helperProc = null;
    }

    public void closeHelper() {
        synchronized (helperLock) {
            if (helperProc != null && helperIn != null) {
                try {
                    helperIn.write("QUIT\n");
                    helperIn.flush();
                    helperProc.waitFor(400, TimeUnit.MILLISECONDS);
                } catch (Throwable ignored) {}
            }
            closeHelperLocked();
        }
    }

    public boolean checkRoot() {
        return exec("true").exitCode == 0;
    }

    public Status readStatus(String currentPkg) {
        Status st = new Status();
        st.targetPkg = currentPkg != null ? currentPkg : "";
        CmdResult r = exec(
                "if [ -x " + HELPER_PATH + " ]; then echo HELPER=1; else echo HELPER=0; fi; " +
                "if [ -e /dev/kmem_drv ]; then echo DRV=1; else echo DRV=0; fi; " +
                "if [ -e /proc/uid_speed ]; then echo LKM=1; cat /proc/uid_speed; else echo LKM=0; fi");
        if (r.exitCode != 0) {
            st.rootOk = false;
            return st;
        }
        st.rootOk = true;
        for (String line : r.output.split("\n")) {
            int eq = line.indexOf('=');
            if (eq <= 0) continue;
            String k = line.substring(0, eq).trim();
            String v = line.substring(eq + 1).trim();
            try {
                switch (k) {
                    case "HELPER": st.helperReady = "1".equals(v); break;
                    case "DRV": st.drvLoaded = "1".equals(v); break;
                    case "LKM": st.lkmLoaded = "1".equals(v); break;
                    case "enabled": st.enabled = "1".equals(v); break;
                    case "soft_off": st.softOff = "1".equals(v); break;
                    case "uid": st.uid = Integer.parseInt(v); break;
                    case "scale_milli": st.scaleMilli = Integer.parseInt(v); break;
                    case "scale_realtime": st.scaleRealtime = "1".equals(v); break;
                    case "trap_cntvct": st.trapCntvct = "1".equals(v); break;
                    case "scale_sleep": st.scaleSleep = "1".equals(v); break;
                    case "total_jump_ms": st.totalJumpMs = Long.parseLong(v); break;
                    case "mono_offset_ms": st.monoOffsetMs = Long.parseLong(v); break;
                    case "hits_gettime": st.hitsGettime = Long.parseLong(v); break;
                    case "hits_sleep": st.hitsSleep = Long.parseLong(v); break;
                    case "hits_vdso": st.hitsVdso = Long.parseLong(v); break;
                    case "hits_cntvct": st.hitsCntvct = Long.parseLong(v); break;
                }
            } catch (NumberFormatException ignored) {}
        }
        if (st.uid > 0 && (st.targetPkg == null || st.targetPkg.isEmpty() || st.uid != resolvedUid)) {
            String p = resolvePkgForUid(st.uid);
            if (!p.isEmpty()) st.targetPkg = p;
        }
        return st;
    }

    private String resolvePkgForUid(int uid) {
        if (uid <= 1000) return "";
        if (uid == resolvedUid) return resolvedPkg;
        CmdResult r = exec("cmd package list packages -U | grep -E 'uid:" + uid + "$' | head -n 1");
        String found = "";
        if (r.exitCode == 0 && r.output != null) {
            Matcher m = Pattern.compile("package:([^\\s]+)\\s").matcher(r.output);
            if (m.find()) found = m.group(1);
        }
        resolvedUid = uid;
        resolvedPkg = found;
        return found;
    }

    public CmdResult loadLkm() {
        return exec("if [ -e /proc/uid_speed ]; then echo already; else insmod " + LKM_PATH + "; fi");
    }

    public CmdResult loadDrv() {
        return exec("if [ -e /dev/kmem_drv ]; then echo already; elif [ -f " + DRV_PATH + " ]; then insmod " + DRV_PATH + "; else echo missing; fi");
    }

    public CmdResult writeProc(String cmd) {
        String safe = cmd.replace("\"", "");
        return exec("printf '%s\\n' \"" + safe + "\" > /proc/uid_speed");
    }

    public FgApp detectForegroundApp() {
        CmdResult r = exec("dumpsys activity activities | grep -E 'topResumedActivity|mResumedActivity'");
        if (r.exitCode != 0) return null;
        Pattern p = Pattern.compile("\\s([A-Za-z0-9_][A-Za-z0-9_.]*)/[^\\s]+");
        String chosen = null;
        for (String line : r.output.split("\n")) {
            Matcher m = p.matcher(line);
            if (!m.find()) continue;
            String pkg = m.group(1);
            if (pkg.equals("com.kmem.toolkit") ||
                pkg.equals("com.lkm.uidspeed") ||
                pkg.equals("com.android.systemui") ||
                pkg.equals("com.android.launcher") ||
                pkg.equals("com.oppo.launcher") ||
                pkg.equals("com.android.permissioncontroller") ||
                pkg.equals("com.sukisu.ultra") ||
                pkg.equals("github.tornaco.android.thanos") ||
                pkg.equals("bin.mt.plus") ||
                pkg.equals("com.android.settings")) {
                continue;
            }
            chosen = pkg;
            break;
        }
        if (chosen == null) return null;

        CmdResult ur = exec("cmd package list packages -U " + chosen + " | grep 'package:" + chosen + " ' | head -n 1");
        if (ur.exitCode != 0) return null;
        Matcher um = Pattern.compile("uid:(\\d+)").matcher(ur.output);
        if (!um.find()) return null;
        FgApp app = new FgApp();
        app.pkg = chosen;
        app.uid = Integer.parseInt(um.group(1));

        CmdResult pr = exec("pidof -s " + chosen + " 2>/dev/null || ps -A -o PID=,NAME= | grep -w '" + chosen + "' | head -n 1");
        if (pr.exitCode == 0 && pr.output != null) {
            Matcher pm = Pattern.compile("^\\s*(\\d+)").matcher(pr.output.trim());
            if (pm.find()) {
                app.pid = Integer.parseInt(pm.group(1));
            }
        }
        return app;
    }

    public String listTableFiles() {
        CmdResult r = exec("mkdir -p " + TABLES_DIR + "; ls -1 " + TABLES_DIR + " 2>/dev/null | grep -E '\\.(ct|kmem|txt)$' || true");
        return r.output != null ? r.output.trim() : "";
    }

    public boolean isUidRunning(int uid) {
        if (uid <= 1000) return false;
        CmdResult r = exec("ps -A -o UID= 2>/dev/null | grep -qw " + uid);
        return r.exitCode == 0;
    }

    public void setProcessPaused(int uid, boolean pause) {
        if (uid <= 1000) return;
        String sig = pause ? "-STOP" : "-CONT";
        exec("pkill " + sig + " -u " + uid + " 2>/dev/null || true");
    }

    public void safeUnloadAndClose(int pausedUid) {
        closeHelper();
        if (pausedUid > 1000) {
            setProcessPaused(pausedUid, false);
        }
        exec("pkill -f 'kmem_helper --pipe' 2>/dev/null || true; " +
             "if [ -e /proc/uid_speed ]; then echo 'off force' > /proc/uid_speed; rmmod uid_speed 2>/dev/null || true; fi; " +
             "for i in 1 2 3 4 5 6; do [ ! -e /dev/kmem_drv ] && break; rmmod kmem_drv 2>/dev/null && break; sleep 0.1; done");
        closeSu();
    }
}
