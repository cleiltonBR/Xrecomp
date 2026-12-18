package fr.adserver.xrecomp;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;

/**
 * Hands the Prepare's log to another app (« Share log » on the launcher), read-only, through a temporary URI grant:
 * content://<app id>.logs/prepare/<TITLEID>/prepare.log; and the game's logcat dump (« Share log » on the companion
 * panel), content://<app id>.logs/game/game.log; and the log of the game's last run, crash included, dumped by the
 * launcher after the game's process ended (« Share the last game's log »), content://<app id>.logs/game/last-game.log.
 * Only files named prepare.log under <files>/prepare, <files>/logs/game.log and <files>/logs/last-game.log are served. A framework ContentProvider rather than AndroidX's FileProvider (the app has no AndroidX).
 * Never anything under <files>/lsfg (the frame generation shaders taken from the player's Lossless.dll,
 * docs/technical/framegen.md): {@link #file} refuses any path that resolves there.
 */
public class LogProvider extends ContentProvider {
    static String authority(Context c) {
        return c.getPackageName() + ".logs";
    }

    static Uri uriFor(Context c, String titleId) {
        return new Uri.Builder().scheme("content").authority(authority(c)).appendPath("prepare")
                .appendPath(titleId).appendPath("prepare.log").build();
    }

    /** The game's log (« Share log » on the companion panel): content://<app id>.logs/game/game.log. */
    static Uri gameUri(Context c) {
        return new Uri.Builder().scheme("content").authority(authority(c)).appendPath("game")
                .appendPath("game.log").build();
    }

    /** The last game's log (« Share the last game's log » in Settings): content://<app id>.logs/game/last-game.log. */
    static Uri lastGameUri(Context c) {
        return new Uri.Builder().scheme("content").authority(authority(c)).appendPath("game")
                .appendPath(LAST_GAME_LOG).build();
    }

    static final String LAST_GAME_LOG = "last-game.log";

    /** Diagnostic build: the whole bundle (« Compartilhar logs (diagnóstico) » in Settings). */
    static final String DIAG_ZIP = "xrecomp-diag.zip";

    static Uri diagUri(Context c) {
        return new Uri.Builder().scheme("content").authority(authority(c)).appendPath("game")
                .appendPath(DIAG_ZIP).build();
    }

    static File diagFile(Context c) {
        return new File(new File(c.getFilesDir(), "logs"), DIAG_ZIP);
    }

    /** v22 GPU state capture: the flag « Capturar estado da GPU » creates, and the
     * [GPUSIG] file the native back end appends the captured frame to. */
    static File gpuCaptureFlagFile(Context c) {
        return new File(new File(c.getFilesDir(), "logs"), "gpu-capture.flag");
    }

    static File gpuStateFile(Context c) {
        return new File(new File(c.getFilesDir(), "logs"), "gpu-state.txt");
    }

    /**
     * Diagnostic bundle (logs-compartilhar): one ZIP with everything that separates the
     * black-screen hypotheses, shareable after the game process has ended (the launcher
     * process dumps the dead game's logcat, as dumpLastGame does): a README header (build,
     * device, when), last-game.log (full dump), breadcrumbs, the per-title journals,
     * discovered.jsonl of each prepared title (icall misses the interpreter covered) and
     * each pack's pack.json (toolkit/env, no game data). Files over 8 MB are skipped and
     * named in the README instead of silently dropped.
     */
    /** Per-entry cap in the bundle: the TAIL is kept (never a silent drop). */
    static final long DIAG_ENTRY_CAP = 24L * 1024 * 1024;

    static boolean buildDiagBundle(Context c) {
        File zip = diagFile(c);
        File d = zip.getParentFile();
        if (d != null && !(d.mkdirs() || d.isDirectory()))
            return false;
        // v5: dump to a temp file and only replace last-game.log with a dump that
        // actually has content, so a failed dump cannot destroy the copy the game
        // process rotated on its clean exit (ShellActivity.onDestroy).
        File last = lastGameLogFile(c);
        File tmp = new File(d, LAST_GAME_LOG + ".tmp");
        boolean dumped = dumpLastGame(c, tmp) && tmp.length() > 2048;
        if (dumped) {
            if (!tmp.renameTo(last)) {
                try (java.io.InputStream in = new java.io.FileInputStream(tmp);
                     java.io.OutputStream out = new java.io.FileOutputStream(last)) {
                    copy(in, out);
                } catch (IOException e) {
                    dumped = false;
                }
                tmp.delete();
            }
        } else {
            tmp.delete();
        }
        boolean haveLast = last.isFile() && last.length() > 0;
        // v5: the whole uid's logcat tail, dumped NOW from the launcher process.
        // An app reads its own uid's lines, so this captures the game session even
        // while it is still running, and even if the exit-info dump above failed
        // or the rotation never happened. This is the entry that cannot go stale.
        File current = new File(d, "current-session.log");
        boolean haveCurrent = dumpUidLogcat(current);
        StringBuilder readme = new StringBuilder();
        readme.append("# XRecomp Logs: diagnostic bundle\n");
        readme.append("# app ").append(c.getString(R.string.xba_version))
              .append(" (").append(c.getPackageName()).append("), Android ")
              .append(android.os.Build.VERSION.RELEASE).append(", ")
              .append(android.os.Build.MANUFACTURER).append(' ').append(android.os.Build.MODEL).append('\n');
        readme.append("# bundled ").append(new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss",
                java.util.Locale.ROOT).format(new java.util.Date())).append('\n');
        readme.append("# diag switches: RECOMP_WAIT_LOG=1, RECOMP_KERNEL_LOG_BUDGET=2000, RECOMP_APU_TRACE nao forcado desde v34 (RECOMP_APU_VOICE_TRACE=1 traz linhas por voz; [AUD]/[APU] health sempre), audio v34: RECOMP_AUDIO_OUT=aaudio|sdl (padrao aaudio), RECOMP_APU_MIXDOWN=hakux|routed (padrao hakux), RECOMP_APU_LOOP_NOTIFY=1 (native default on, =0 disables), RECOMP_APU_LOOP_COALESCE=1 (native default on, =0 disables; v8 dosagem + [SND] consumo), RECOMP_APU_LOOP_NOTIFY_DUAL=1 (native default on, =0 disables; v9 notifier nas duas paginas + word chain), RECOMP_GUEST_CPUS=all (ShellActivity defaults); v12 RECOMP_APU_LOOP_NOTIFY_IDX3 opt-in (=1 reproduz v11, que congelou no logo EA; default OFF) + RECOMP_APU_LOOP_NOTIFY_IDX3_ONDEMAND=1 (native default on, =0 disables; arma o notifier indice 3 so ao detectar o spin do teardown cs=0x002F48D8 caller=0x002EBF98 no [CS-STORM], desarma ao consumir/timeout 5s/64 posts; linhas [VOICE] idx3 on-demand ARMED/DISARMED + idx3_armed/idx3_od_posts/idx3_arms no [SND]) + [LIST] pertinencia ctx+488/490/498/4A0 + cons3 no [SND]; v13 RECOMP_APU_IDX3_LIST_POST=1 (native default on, =0 disables; enquanto armado escreve slot3=1 dual-page nos membros das listas DSOUND, dosado 500ms) + trace [DONE] boot-ref/armed antes/depois de cada DPC (orcamento 10 boot + 12/arm) + [TRACE] contadores no heartbeat + [LIST] bad_node/prev_flink nas duas paginas; v14 RECOMP_APU_IDLE_RETIRE=1 (native default on, =0 disables; apos o primeiro arm, membro com word&0x8001==0x8001 recebe trap FEV idle do ultimo HW p/ o retire limpar o 0x8000, dosado 500ms, linhas [RETIRE] present/result/blocked + retire_* no [TRACE]); v15 gatilho generico RECOMP_APU_GENERIC_ARM=1 (native default on, =0 volta ao cs/caller do MOH; arma em qualquer [CS-STORM] sustentado) + RECOMP_APU_STATE_ARM=1 (native default on, =0 disables; arma pelo membro preso word&0x8001 em 2 heartbeats, src=stuck-state no ARMED) + [CUT] no heartbeat (threads guest estado/ord/ret/kcalls, reads/last_read age, completions apc/port/failed_sync, opens/open_fail last_open_fail, async_io, pad_reads/buttons_or/analog_or)\n");
        readme.append("# renderer/driver: RECOMP_GPU (Settings > Graphics > Renderer, global or per game: unset=Auto/OpenGL unless the title profile forces software, 1=OpenGL, vulkan=Vulkan renderer, 0=Software); with RECOMP_GPU=vulkan ShellActivity sets RECOMP_VK_DRIVER_DIR/_LIB/_ID + RECOMP_VK_HOOK_DIR from the selected Vulkan driver (Settings > Graphics > Vulkan driver, per-game choice wins; unset = system Vulkan driver; RECOMP_VK_DRIVER=system in recomp.cfg forces the system driver) and logs one [DRIVER] line (console/renderer/selected/applied); Vulkan probe failure falls back to GLES natively\n");
        readme.append("# current-session.log: uid logcat tail dumped at bundle time (newest session, running or not)\n");
        readme.append("# gpu-state.txt: [GPUSIG] one-frame GPU captures (Settings > Advanced > Capturar estado da GPU), when armed\n");
        readme.append("# last-game.log: ").append(dumped ? "fresh exit-info dump" : "rotated copy kept (fresh dump unavailable)").append('\n');
        if (!haveLast)
            readme.append("# WARNING: no last-game.log\n");
        if (!haveCurrent)
            readme.append("# WARNING: current-session.log could not be dumped\n");
        java.util.List<File[]> entries = new java.util.ArrayList<>();   // {file, name-in-zip as File}
        java.util.List<String> names = new java.util.ArrayList<>();
        if (haveCurrent) { entries.add(new File[] {current}); names.add("current-session.log"); }
        if (haveLast) { entries.add(new File[] {last}); names.add(LAST_GAME_LOG); }
        File crumbs = Breadcrumbs.file(c);
        if (crumbs.isFile()) { entries.add(new File[] {crumbs}); names.add("breadcrumbs.txt"); }
        File gameLog = gameLogFile(c);
        if (gameLog.isFile()) { entries.add(new File[] {gameLog}); names.add("game.log"); }
        File gpuState = gpuStateFile(c);
        if (gpuState.isFile()) { entries.add(new File[] {gpuState}); names.add("gpu-state.txt"); }
        collect(entries, names, readme, new File(c.getFilesDir(), "journal"), "journal/", ".jsonl");
        File work = new File(c.getFilesDir(), "work");
        File[] titles = work.listFiles();
        if (titles != null)
            for (File t : titles) {
                File disc = new File(t, "discovered.jsonl");
                if (disc.isFile()) { entries.add(new File[] {disc}); names.add("work/" + t.getName() + "/discovered.jsonl"); }
            }
        File packs = new File(c.getFilesDir(), Pack.PACKS_DIR);
        File[] packDirs = packs.listFiles();
        if (packDirs != null)
            for (File p : packDirs) {
                File pj = new File(p, Pack.JSON);
                if (pj.isFile()) { entries.add(new File[] {pj}); names.add("packs/" + p.getName() + "/pack.json"); }
            }
        java.text.SimpleDateFormat fmt = new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", java.util.Locale.ROOT);
        readme.append("# entries (name, bytes, modified):\n");
        for (int i = 0; i < entries.size(); i++) {
            File f = entries.get(i)[0];
            readme.append("#   ").append(names.get(i)).append(' ').append(f.length())
                  .append(' ').append(fmt.format(new java.util.Date(f.lastModified())));
            if (f.length() > DIAG_ENTRY_CAP)
                readme.append(" (tail ").append(DIAG_ENTRY_CAP).append(" bytes kept)");
            readme.append('\n');
        }
        try (java.util.zip.ZipOutputStream out = new java.util.zip.ZipOutputStream(
                new java.io.BufferedOutputStream(new java.io.FileOutputStream(zip)))) {
            out.putNextEntry(new java.util.zip.ZipEntry("README.txt"));
            out.write(readme.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
            out.closeEntry();
            for (int i = 0; i < entries.size(); i++) {
                File f = entries.get(i)[0];
                out.putNextEntry(new java.util.zip.ZipEntry(names.get(i)));
                try (java.io.InputStream in = new java.io.FileInputStream(f)) {
                    long skip = f.length() - DIAG_ENTRY_CAP;
                    if (skip > 0) {
                        out.write(("# ... head truncated, tail kept ...\n")
                                .getBytes(java.nio.charset.StandardCharsets.UTF_8));
                        long skipped = 0;
                        while (skipped < skip) {
                            long n = in.skip(skip - skipped);
                            if (n <= 0) break;
                            skipped += n;
                        }
                    }
                    copy(in, out);
                }
                out.closeEntry();
            }
        } catch (IOException e) {
            return false;
        }
        return zip.isFile() && zip.length() > 0;
    }

    /** This uid's logcat tail (all our processes, game included) into f. */
    static boolean dumpUidLogcat(File f) {
        File d = f.getParentFile();
        if (d != null && !(d.mkdirs() || d.isDirectory()))
            return false;
        try (java.io.FileOutputStream out = new java.io.FileOutputStream(f)) {
            out.write(("# XRecomp Logs: uid logcat tail at bundle time\n")
                    .getBytes(java.nio.charset.StandardCharsets.UTF_8));
            logcat(out, "-b", "main,system,crash", "-t", "100000");
        } catch (IOException e) {
            return false;
        }
        return f.isFile() && f.length() > 0;
    }

    private static void collect(java.util.List<File[]> entries, java.util.List<String> names,
                                StringBuilder readme, File dir, String prefix, String suffix) {
        File[] fs = dir.listFiles();
        if (fs == null)
            return;
        java.util.Arrays.sort(fs);
        for (File f : fs)
            if (f.isFile() && f.getName().endsWith(suffix)) {
                entries.add(new File[] {f});
                names.add(prefix + f.getName());
            }
    }

    /** <files>/logs/last-game.log: the game process's last run, written by {@link #dumpLastGame}. */
    static File lastGameLogFile(Context c) {
        return new File(new File(c.getFilesDir(), "logs"), LAST_GAME_LOG);
    }

    /**
     * The library check's report (« Share report », XBA-130): content://<app id>.logs/check/compat-results.jsonl, the
     * file LibraryCheck.resultsFile names (one line per title: no game data).
     */
    static Uri reportUri(Context c) {
        return new Uri.Builder().scheme("content").authority(authority(c)).appendPath(LibraryCheck.DIR)
                .appendPath(LibraryCheck.RESULTS).build();
    }

    /** <files>/logs/game.log: the game process's logcat, dumped by {@link #dumpOwnLogcat}. */
    static File gameLogFile(Context c) {
        return new File(new File(c.getFilesDir(), "logs"), "game.log");
    }

    /**
     * This process's logcat (an app reads its own lines without a permission) into f, the last 100000 lines: the
     * runtime's stdout and stderr go to logcat (tag xboxrecomp). False when nothing could be written.
     */
    static boolean dumpOwnLogcat(File f) {
        File d = f.getParentFile();
        if (d != null && !(d.mkdirs() || d.isDirectory()))
            return false;
        try {
            Process p = new ProcessBuilder("logcat", "-d", "-v", "threadtime", "-t", "100000",
                                           "--pid=" + android.os.Process.myPid())
                    .redirectErrorStream(true).redirectOutput(f).start();
            if (!p.waitFor(10, java.util.concurrent.TimeUnit.SECONDS))
                p.destroy();
        } catch (IOException e) {
            return false;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
        return f.isFile() && f.length() > 0;
    }

    /**
     * The game's last run into f, for « Share the last game's log » (the launcher runs in its own process, under the
     * same user id, so it still reads what the game's process logged once that process has died): how the system says
     * the process ended (ApplicationExitInfo: crash, native crash, not responding, killed…), the process's own lines
     * (logcat main, system and crash buffers, --pid of the dead process), then the crash buffer as a whole (the native
     * backtrace is logged by crash_dump, a process of its own under our user id), and the system's trace for a « not
     * responding » end (text; a native crash's trace is a tombstone protobuf, its backtrace is in the crash buffer).
     * False when nothing could be written.
     */
    static boolean dumpLastGame(Context c, File f) {
        File d = f.getParentFile();
        if (d != null && !(d.mkdirs() || d.isDirectory()))
            return false;
        android.app.ApplicationExitInfo exit = lastGameExit(c);
        try (java.io.FileOutputStream out = new java.io.FileOutputStream(f)) {
            StringBuilder head = new StringBuilder("# XRecomp: the game's last run\n");
            head.append("# app ").append(c.getString(R.string.xba_version)).append(", Android ")
                .append(android.os.Build.VERSION.RELEASE).append(", ").append(android.os.Build.MANUFACTURER)
                .append(' ').append(android.os.Build.MODEL).append('\n');
            if (exit == null)
                head.append("# no record of how the game's process ended: the last lines of the app's log\n");
            else
                head.append(exitHeader(exit.getPid(), exit.getTimestamp(), reasonName(exit.getReason()),
                                       exit.getStatus(), exit.getDescription()));
            out.write(head.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
            if (exit != null) {
                section(out, "the game process's log (pid " + exit.getPid() + ")");
                logcat(out, "-b", "main,system,crash", "-t", "100000", "--pid=" + exit.getPid());
            } else {
                section(out, "the app's log");
                logcat(out, "-b", "main,system,crash", "-t", "100000");
            }
            section(out, "crash buffer");
            logcat(out, "-b", "crash");
            if (exit != null && exit.getReason() == android.app.ApplicationExitInfo.REASON_ANR) {
                section(out, "system trace");
                try (java.io.InputStream in = exit.getTraceInputStream()) {
                    if (in != null)
                        copy(in, out);
                } catch (IOException e) {
                    out.write(("(trace unreadable: " + e + ")\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
            }
        } catch (IOException e) {
            return false;
        }
        return f.isFile() && f.length() > 0;
    }

    /** The newest end of the game's process (the main one, named after the package), or null. */
    private static android.app.ApplicationExitInfo lastGameExit(Context c) {
        android.app.ActivityManager am = c.getSystemService(android.app.ActivityManager.class);
        if (am == null)
            return null;
        try {
            for (android.app.ApplicationExitInfo x : am.getHistoricalProcessExitReasons(c.getPackageName(), 0, 16))
                if (c.getPackageName().equals(x.getProcessName()))
                    return x;   // newest first
        } catch (RuntimeException e) {
            // no record
        }
        return null;
    }

    /** The header lines of the dump: when and how the game's process ended. */
    static String exitHeader(int pid, long time, String reason, int status, String description) {
        java.text.SimpleDateFormat fmt = new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", java.util.Locale.ROOT);
        return "# game process " + pid + " ended " + fmt.format(new java.util.Date(time)) + ": " + reason
               + (status != 0 ? ", status " + status : "")
               + (description == null || description.isEmpty() ? "" : " (" + description + ")") + "\n";
    }

    /** ApplicationExitInfo's reason, in words. */
    static String reasonName(int r) {
        switch (r) {
        case android.app.ApplicationExitInfo.REASON_CRASH_NATIVE: return "native crash";
        case android.app.ApplicationExitInfo.REASON_CRASH: return "Java exception";
        case android.app.ApplicationExitInfo.REASON_ANR: return "not responding";
        case android.app.ApplicationExitInfo.REASON_LOW_MEMORY: return "killed for memory";
        case android.app.ApplicationExitInfo.REASON_EXIT_SELF: return "exited";
        case android.app.ApplicationExitInfo.REASON_SIGNALED: return "killed by a signal";
        case android.app.ApplicationExitInfo.REASON_USER_REQUESTED: return "stopped by the user";
        case android.app.ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: return "killed for resource use";
        case android.app.ApplicationExitInfo.REASON_INITIALIZATION_FAILURE: return "failed to start";
        case android.app.ApplicationExitInfo.REASON_PERMISSION_CHANGE: return "killed: permission change";
        case android.app.ApplicationExitInfo.REASON_DEPENDENCY_DIED: return "killed: a dependency died";
        default: return "reason " + r;
        }
    }

    private static void section(java.io.OutputStream out, String name) throws IOException {
        out.write(("\n# ---- " + name + " ----\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
    }

    /** logcat -d -v threadtime with these arguments, appended to out (an app reads its own user id's lines). */
    private static void logcat(java.io.OutputStream out, String... args) throws IOException {
        java.util.List<String> cmd = new java.util.ArrayList<>(java.util.Arrays.asList("logcat", "-d", "-v",
                                                                                       "threadtime"));
        cmd.addAll(java.util.Arrays.asList(args));
        Process p;
        try {
            p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
        } catch (IOException e) {   // no logcat (a test host): said in the file, the rest is still written
            out.write(("(logcat unavailable: " + e.getMessage() + ")\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
            return;
        }
        try (java.io.InputStream in = p.getInputStream()) {
            copy(in, out);
        }
        try {
            if (!p.waitFor(10, java.util.concurrent.TimeUnit.SECONDS))
                p.destroy();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            p.destroy();
        }
    }

    private static void copy(java.io.InputStream in, java.io.OutputStream out) throws IOException {
        byte[] b = new byte[64 * 1024];
        for (int n; (n = in.read(b)) > 0; )
            out.write(b, 0, n);
    }

    @Override
    public boolean onCreate() {
        return true;
    }

    /** The file behind a URI, or null when it is not a Prepare log or the game's log. */
    private File file(Uri uri) {
        Context c = getContext();
        if (c == null)
            return null;
        File f = servable(c, uri);
        if (f == null)
            return null;
        try {
            String path = f.getCanonicalPath();
            for (String own : new String[] {"lsfg", VkDrivers.DIR}) {   // shader cache, custom Vulkan drivers
                File d = new File(c.getFilesDir(), own).getCanonicalFile();
                if (path.startsWith(d.getPath() + File.separator))
                    return null;
            }
        } catch (IOException e) {
            return null;
        }
        return f;
    }

    /**
     * A key a Prepare log can be under: an Xbox title ID, or « &lt;console&gt;-&lt;key&gt; » for a console that
     * prepares, with the key rule of Console.packDirName (a GameCube disc is « gc-GALE01-0 », « gc-GALE01-0-D2 »).
     * Derived from Console so a new console cannot be forgotten here; the canonical-path check still keeps the file
     * under files/prepare.
     */
    static boolean preparedKey(String tid) {
        if (tid == null)
            return false;
        if (tid.matches("[0-9A-Fa-f]{1,8}"))
            return true;
        Console con = Console.ofKey(tid);
        return con != Console.XBOX && con.prepares()
               && tid.substring(con.id.length() + 1).matches("[A-Za-z0-9_-]{1,40}");
    }

    private static File servable(Context c, Uri uri) {
        java.util.List<String> seg = uri.getPathSegments();
        if (seg.size() == 2 && seg.get(0).equals("game") && seg.get(1).equals("game.log"))
            return gameLogFile(c);
        if (seg.size() == 2 && seg.get(0).equals("game") && seg.get(1).equals(LAST_GAME_LOG))
            return lastGameLogFile(c);
        if (seg.size() == 2 && seg.get(0).equals("game") && seg.get(1).equals(DIAG_ZIP))
            return diagFile(c);
        if (seg.size() == 2 && seg.get(0).equals(LibraryCheck.DIR) && seg.get(1).equals(LibraryCheck.RESULTS))
            return LibraryCheck.resultsFile(c.getFilesDir());
        if (seg.size() != 3 || !seg.get(0).equals("prepare") || !seg.get(2).equals("prepare.log"))
            return null;
        String tid = seg.get(1);
        if (!preparedKey(tid))
            return null;
        File f = new File(new File(new File(c.getFilesDir(), "prepare"), tid), "prepare.log");
        try {
            File root = new File(c.getFilesDir(), "prepare").getCanonicalFile();
            if (!f.getCanonicalPath().startsWith(root.getPath() + File.separator))
                return null;
        } catch (IOException e) {
            return null;
        }
        return f;
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!"r".equals(mode))
            throw new SecurityException("read-only");
        File f = file(uri);
        if (f == null || !f.isFile())
            throw new FileNotFoundException(uri.toString());
        return ParcelFileDescriptor.open(f, ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
        File f = file(uri);
        if (f == null || !f.isFile())
            return null;
        String[] cols = projection != null ? projection
                                           : new String[] { OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE };
        MatrixCursor c = new MatrixCursor(cols, 1);
        Object[] row = new Object[cols.length];
        for (int i = 0; i < cols.length; i++) {
            if (OpenableColumns.DISPLAY_NAME.equals(cols[i]))
                row[i] = uri.getPathSegments().get(0).equals("game") ? uri.getPathSegments().get(1)
                         : uri.getPathSegments().get(0).equals(LibraryCheck.DIR) ? LibraryCheck.RESULTS
                         : "prepare-" + uri.getPathSegments().get(1) + ".log";
            else if (OpenableColumns.SIZE.equals(cols[i]))
                row[i] = f.length();
        }
        c.addRow(row);
        return c;
    }

    @Override
    public String getType(Uri uri) {
        java.util.List<String> seg = uri.getPathSegments();
        return seg.size() == 2 && seg.get(1).equals(DIAG_ZIP) ? "application/zip" : "text/plain";
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        throw new UnsupportedOperationException();
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException();
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException();
    }
}
