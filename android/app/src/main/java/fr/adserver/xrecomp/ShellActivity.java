package fr.adserver.xrecomp;

import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.Looper;
import android.provider.DocumentsContract;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.KeyEvent;
import android.view.MotionEvent;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLControllerManager;

import java.io.File;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The app shell every title uses: SDL loads libSDL2.so, then libmain.so, and calls its SDL_main.
 * Started by LauncherActivity (the launcher and game picker, XBA-41 / XBA-54) once a game is set up.
 *
 * On a device with a second screen (AYN Thor) the in-game CompanionPanel goes there (CompanionScreen; shown in
 * onStart, dismissed in onStop; docs/android/app-shell.md « Dual screen »).
 *
 * The in-game menu (GameMenu, docs/android/app-shell.md « In-game menu ») is a View layer over SDL's surface: every
 * key, joystick and touch event passes through it first (dispatchKeyEvent, dispatchGenericMotionEvent,
 * dispatchTouchEvent), and what it takes never reaches SDL.
 */
public class ShellActivity extends SDLActivity {
    private CompanionScreen companion;
    private CompanionPanel panel;
    private GameMenu menu;
    /** The overlay pad both the companion panel and the on-screen pad drive (XBA-42). */
    private final OverlayMixer mixer = new OverlayMixer(new NativeOverlay(this));
    private TouchControls touch;
    /** A console game without a valid pack: its interpreter runs it (SlowNote says so when far below speed). */
    private boolean unprepared;
    /** « shell: fps N » every 10 s while started, panel or not (Device check: fps with the panel on and off). */
    private final android.os.Handler fpsLog = new android.os.Handler(android.os.Looper.getMainLooper());
    private final Runnable fpsTick = new Runnable() {
        @Override
        public void run() {
            int[] st = stats();
            /* Diagnostic build: log every tick, fps 0 included. On a black screen the old
             * condition (fps > 0) went silent exactly when the line mattered; a tick that
             * keeps arriving with fps 0 / draws frozen separates "process alive, no frames"
             * from "process dead", and the draw count shows whether rendering still runs. */
            Log.i(LauncherActivity.TAG, String.format(Locale.ROOT,
                                                      "shell: diag heartbeat fps %.1f, %d draws, companion %s",
                                                      st != null ? st[0] / 100f : -1f, st != null ? st[1] : -1,
                                                      companion != null && companion.isShowing() ? "shown" : "off"));
            fpsLog.postDelayed(this, 10_000);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        /* The chosen game folder, as RECOMP_GAME_DIR, before SDLActivity starts anything: SDL_main runs later on
         * SDLThread, and recomp_app_start reads it in recomp_storage_resolve. The process environment is libc's, so
         * native getenv sees it. Set here, it wins over a RECOMP_GAME_DIR line in recomp.cfg. */
        String rom = GameStore.launchedRom(this);
        String dir = rom != null ? rom : GameStore.chosenDir(this);
        /* A GBA ROM launched from the library (XBA-157) may be a document of a library folder seen through the Storage
         * Access Framework: opened here, its descriptor handed over as "fd:N" (detached: the game process keeps it for
         * its life; the runtime reads it from offset 0). Unreachable: "fd:-1", which the runtime reports. */
        java.util.List<String> parts = rom != null && rom.startsWith("content:") ? GameStore.launchedRomParts(this)
                                                                                : java.util.Collections.emptyList();
        if (!parts.isEmpty()) {
            /* A PS1 disc's .cue among documents (XBA-168): its tracks opened here and named in a .cue of our own as
             * /proc/self/fd/N (Ps1Cue); unreachable: "fd:-1", which the runtime reports. */
            String cue = Ps1Cue.runtimeCue(rom, parts, u -> getContentResolver().openInputStream(Uri.parse(u)),
                                           this::documentName, DiscImages.contentOpener(this),
                                           new File(getCacheDir(), "ps1"));
            Log.i(LauncherActivity.TAG, "shell: cue sheet " + rom + " (" + parts.size() + " track file(s)) -> "
                                        + (cue != null ? cue : "unreachable"));
            dir = cue != null ? cue : "fd:-1";
        } else if (rom != null && rom.startsWith("content:")) {
            String spec = romDescriptor(rom, DiscImages.contentOpener(this));
            Log.i(LauncherActivity.TAG, "shell: ROM document " + rom + " -> " + (spec != null ? spec : "unreachable"));
            dir = spec != null ? spec : "fd:-1";
        }
        /* A game of another console (XBA-147) is a file, handed over as it is: the native side reads its console and
         * title key and gives it to that console's runtime (pack_loader.c; the GBA needs no pack). Said here for the
         * device check. */
        if (dir != null && new File(dir).isFile()) {
            Pack.Route r = Pack.route(getFilesDir(), new File(dir));
            if (r != null && r.console != Console.XBOX) {
                Log.i(LauncherActivity.TAG, "shell: " + r.console.id + " game " + r.key + ", pack " + r.check);
                unprepared = r.check != Pack.Check.VALID;   // the interpreter runs it (XRECOMP-13: SlowNote)
            }
        }
        /* A disc image read in place (XBA-126): the folder is its companion (XBEs and disc.json); the runtime gets
         * the image itself, its path or fds opened here from the persisted documents. Opened again at every
         * process start, so a quick reboot or a hand-over to another image (both a new process) finds it too.
         * Unreachable (SD card out, permission gone): "fd:-1", which the runtime reports as no game data. */
        DiscImages.Disc disc = dir == null || rom != null ? null : DiscImages.read(new java.io.File(dir));
        if (disc != null) {
            String spec = DiscImages.runtimeSpec(disc, DiscImages.contentOpener(this));
            Log.i(LauncherActivity.TAG, "shell: disc image " + DiscImages.label(disc) + " (" + disc.kind + ") -> "
                                        + (spec != null ? spec : "unreachable"));
            dir = spec != null ? spec : "fd:-1";
        }
        if (dir != null) {
            try {
                Os.setenv("RECOMP_GAME_DIR", dir, true);
            } catch (ErrnoException e) {
                Log.w(LauncherActivity.TAG, "shell: cannot set RECOMP_GAME_DIR", e);
            }
        }
        ShaderWarmup.cancel(this);   // an N64 shader warm-up never runs next to a game (its GPU memory, its driver)
        applyAutoResume();
        applyPerfOverlay();
        GamePerf.beginRun(this);   // the run summary (host_perf_line.h), for the « game » performance transaction
        applyCheats(rom != null);
        Console console = applyGameSettings(rom != null);
        applyVkDriver(rom != null, console);   // after the settings: RECOMP_GPU decides an Xbox game's driver
        boolean checked = LibraryCheck.applyRunEnv(this);   // a library check's run: status file and pad script (XBA-130)
        applyBuiltinPad();
        /* Diagnostic build (logs-compartilhar): safe, already-existing runtime switches on by
         * default, only when nothing else set them. RECOMP_WAIT_LOG logs waits that timed out
         * or lasted >= 500 ms (what a title is blocked on); the kernel log budget is raised so
         * early-init visibility lasts longer. File-open failures, the [READ] 10 s summary and
         * the periodic [KERNEL]/[GPU]/perf lines already log by default.
         * v3 experiment: RECOMP_GUEST_CPUS=all is forced (guest threads unpinned, truly
         * parallel on host cores) to test whether the mission black screen -- a main-thread
         * critical-section polling spin at ~1.4M enters/s -- is starvation of the producer
         * thread on the one pinned core. Reversible: remove this block and the arm64 default
         * (one core, for x86 store ordering) returns. The boot log line below proves it. */
        try {
            if (Os.getenv("RECOMP_WAIT_LOG") == null)
                Os.setenv("RECOMP_WAIT_LOG", "1", true);
            if (Os.getenv("RECOMP_KERNEL_LOG_BUDGET") == null)
                Os.setenv("RECOMP_KERNEL_LOG_BUDGET", "2000", true);
            /* v4: the spin is a DirectSound GetStatus poll waiting for a voice to
             * finish; RECOMP_APU_TRACE adds voice positions/VSTAT/[APU-IRQ] lines.
             * v6 fix: the v5 log proved the waited-on voices loop a 31-sample
             * silent segment forever (loop=1, paused=0), so no completion
             * notifier/IRQ ever reached the guest DSOUND ISR that clears
             * PLAYING. RECOMP_APU_LOOP_NOTIFY posts that notifier at every
             * completed loop wrap. */
            /* v34: RECOMP_APU_TRACE is no longer forced. It turned on the
             * per-voice position/VSTAT lines (~40 voices every 60 VP
             * frames; 89k lines in the v33 session, init pushed out of
             * the shared log, fprintf jitter on the frame thread). The
             * aggregates are always on ([APU] health/health2, [AUD]);
             * RECOMP_APU_VOICE_TRACE=1 brings the per-voice lines back
             * when a diagnosis needs them. */
            if (Os.getenv("RECOMP_APU_LOOP_NOTIFY") == null)
                Os.setenv("RECOMP_APU_LOOP_NOTIFY", "1", true);
            /* v22 GPU state capture: the flag file Settings > Advanced creates and
             * the [GPUSIG] file the back end appends to (in the diagnostic ZIP).
             * Always set: the back ends only stat the flag once a flip. */
            java.io.File logsDir = new java.io.File(getFilesDir(), "logs");
            Os.setenv("RECOMP_GPU_SIGDUMP",
                    new java.io.File(logsDir, "gpu-capture.flag").getAbsolutePath(), true);
            Os.setenv("RECOMP_GPU_CAPTURE_FILE",
                    new java.io.File(logsDir, "gpu-state.txt").getAbsolutePath(), true);
            String guestCpusWas = Os.getenv("RECOMP_GUEST_CPUS");
            Os.setenv("RECOMP_GUEST_CPUS", "all", true);
            Log.i(LauncherActivity.TAG, "shell: diag build v15: guest CPUs=multi (RECOMP_GUEST_CPUS=all, was "
                                        + guestCpusWas + ") RECOMP_WAIT_LOG=" + Os.getenv("RECOMP_WAIT_LOG")
                                        + " RECOMP_KERNEL_LOG_BUDGET=" + Os.getenv("RECOMP_KERNEL_LOG_BUDGET")
                                        + " RECOMP_APU_TRACE=" + Os.getenv("RECOMP_APU_TRACE")
                                        + " RECOMP_APU_LOOP_NOTIFY=" + Os.getenv("RECOMP_APU_LOOP_NOTIFY"));
        } catch (ErrnoException e) {
            Log.w(LauncherActivity.TAG, "shell: cannot set diag env", e);
        }
        super.onCreate(savedInstanceState);
        if (mBrokenLibraries)
            return;   // SDLActivity shows its error dialog and finishes
        playBegin();
        startCrumbs(console, rom != null);
        SystemBars.hide(this);   // full screen: no status bar, no gesture pill (XBA-99)
        applyGameTheme();
        menu = new GameMenu(this, new MenuHost());
        touch = new TouchControls(this, mixer, () -> PadDevices.any(this));
        touch.layout(TouchPad.layoutFor(console, ps1Analog()));   // the console's own buttons (XBA-158 / 168 / 174)
        touch.game(GameLanguage.runningTitleId(this));   // its own touch layout, if it has one (XBA-207)
        touch.checkRun(checked);   // never the on-screen pad during a library check
        if (console == Console.N64)   // « Compilation des shaders… 7/13 » while the Vulkan RDP builds its pipelines
            new ShaderOverlay(this, MenuNative::nativeShaderProgress).attach();
        if (unprepared)   // « Not prepared: running at 7 % speed. Prepare it for a playable speed. » (XRECOMP-13)
            new SlowNote(this, MenuNative::nativeSpeedPercent).attach();
        touch.attach();   // under the menu
        menu.attach();
        companion = new CompanionScreen(this, "shell", ctx -> {
            panel = new CompanionPanel(ctx, new NativeSink(), ShellActivity::stats);
            return panel;
        }, new KeyForwarder());
    }

    /** A document's display name (a PS1 track's file name, Ps1Cue), or null. */
    private String documentName(String uri) {
        try (Cursor c = getContentResolver().query(Uri.parse(uri),
                                                   new String[] { DocumentsContract.Document.COLUMN_DISPLAY_NAME },
                                                   null, null, null)) {
            return c != null && c.moveToFirst() ? c.getString(0) : null;
        } catch (RuntimeException e) {
            Log.w(LauncherActivity.TAG, "shell: no name for " + uri, e);
            return null;
        }
    }

    /**
     * XBA-166: the discs of the PlayStation game being played (title ID « ps1-... »), for the menu's Change disc:
     * Ps1Discs over the files beside the launched disc (a path's folder; a document's folder listed through its tree,
     * else the library index's items of that folder). Empty for any other game.
     */
    private java.util.List<Ps1Discs.Disc> ps1Discs() {
        String rom = GameStore.launchedRom(this), tid = GameStore.launchedTitleId(this);
        if (rom == null || tid == null || !tid.startsWith("ps1-"))
            return java.util.Collections.emptyList();
        java.util.Map<String, String> sib = new java.util.LinkedHashMap<>();
        String current;
        if (!rom.startsWith("content:")) {
            File f = new File(rom);
            current = f.getName();
            File[] ls = f.getParentFile() != null ? f.getParentFile().listFiles() : null;
            if (ls != null)
                for (File x : ls)
                    if (x.isFile())
                        sib.put(x.getName(), x.getAbsolutePath());
            return Ps1Discs.find(current, sib, spec -> readText(new java.io.FileInputStream(spec)));
        }
        Uri u = Uri.parse(rom);
        String doc, tree;
        try {
            doc = DocumentsContract.getDocumentId(u);
            tree = DocumentsContract.getTreeDocumentId(u);
        } catch (RuntimeException e) {
            return java.util.Collections.emptyList();
        }
        Uri treeUri = DocumentsContract.buildTreeDocumentUri(u.getAuthority(), tree);
        String name = documentName(rom);
        current = name != null ? name : doc.substring(doc.lastIndexOf('/') + 1);
        int slash = doc.lastIndexOf('/');
        String parent = slash > 0 ? doc.substring(0, slash) : tree;
        try (Cursor c = getContentResolver().query(DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, parent),
                new String[] { DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                               DocumentsContract.Document.COLUMN_DISPLAY_NAME }, null, null, null)) {
            while (c != null && c.moveToNext())
                sib.put(c.getString(1), DocumentsContract.buildDocumentUriUsingTree(treeUri, c.getString(0)).toString());
        } catch (RuntimeException e) {
            Log.w(LauncherActivity.TAG, "shell: the disc's folder cannot be listed, the library index instead", e);
        }
        if (sib.isEmpty())
            for (java.util.Map.Entry<String, String> e : Ps1Discs.siblingsFromIndex(
                     LibraryIndex.read(Library.indexFile(getFilesDir())), doc).entrySet())
                sib.put(e.getKey(), DocumentsContract.buildDocumentUriUsingTree(treeUri, e.getValue()).toString());
        return Ps1Discs.find(current, sib, spec -> readText(getContentResolver().openInputStream(Uri.parse(spec))));
    }

    private static String readText(java.io.InputStream in) throws java.io.IOException {
        if (in == null)
            throw new java.io.IOException("cannot open");
        try (java.io.InputStream s = in) {
            byte[] b = new byte[Ps1Discs.M3U_MAX];
            int n = 0, r;
            while (n < b.length && (r = s.read(b, n, b.length - n)) > 0)
                n += r;
            return new String(b, 0, n, java.nio.charset.StandardCharsets.UTF_8);
        }
    }

    /**
     * What the runtime opens for a disc chosen in the menu: a path as it is; a document as « fd:N » (detached), a
     * .cue document as a .cue of our own naming its tracks' descriptors (Ps1Cue, its tracks from the library index);
     * null when it cannot be opened.
     */
    private String ps1DiscSpec(Ps1Discs.Disc d) {
        if (!d.spec.startsWith("content:"))
            return d.spec;
        if (".cue".equals(Ps1Discs.ext(d.name))) {
            java.util.List<String> parts = PrepareService.cueParts(getFilesDir(), d.spec);
            if (parts.isEmpty())
                return null;
            return Ps1Cue.runtimeCue(d.spec, parts, x -> getContentResolver().openInputStream(Uri.parse(x)),
                                     this::documentName, DiscImages.contentOpener(this),
                                     new File(getCacheDir(), "ps1/disc" + d.number));
        }
        return romDescriptor(d.spec, DiscImages.contentOpener(this));
    }

    /** "fd:N" for a ROM document (its descriptor detached, the caller's to keep), or null when it cannot be opened. */
    static String romDescriptor(String uri, DiscImages.Opener opener) {
        try {
            int fd = opener.open(uri);
            return fd >= 0 ? "fd:" + fd : null;
        } catch (java.io.IOException | RuntimeException e) {
            Log.w(LauncherActivity.TAG, "shell: cannot open " + uri, e);
            return null;
        }
    }

    /**
     * The game theme's colours for the in-game menu and the bottom screen's panel (docs/android/app-shell.md « Game
     * theme »), before they are built: from the launcher's cache, read once at game start; tokens only, no bitmaps.
     * None cached, or the player's « Off »: the stock colours.
     */
    private void applyGameTheme() {
        String tid = GameLanguage.runningTitleId(this);
        GameTheme g = null;
        try {
            g = GameTheme.load(this, tid);
        } catch (RuntimeException e) {
            Log.w(LauncherActivity.TAG, "shell: theme unreadable, stock colours", e);
        }
        Theme.apply(g != null ? g.colors : Theme.Colors.STOCK);
        Log.i(LauncherActivity.TAG, g != null ? "shell: " + g.logLine().substring("launcher: ".length())
                                              : "shell: theme " + tid + ": stock");
    }

    /**
     * RECOMP_PAD_BUILTIN (XBA-123, src/input/input_ports.h): the handheld's own pad (the gamepad that is not external,
     * PadDevices) is port 1 unless the Controls screen pins another there. Unset on a phone.
     */
    private void applyBuiltinPad() {
        String key = PadPorts.builtinKey(PadDevices.connected(this));
        try {
            if (key != null)
                Os.setenv(PadPorts.BUILTIN_ENV, key, true);
            else
                Os.unsetenv(PadPorts.BUILTIN_ENV);
        } catch (ErrnoException e) {
            Log.w(LauncherActivity.TAG, "shell: cannot set " + PadPorts.BUILTIN_ENV, e);
        }
        Log.i(LauncherActivity.TAG, "shell: controllers " + PadDevices.connected(this)
                                    + (key != null ? ", built-in " + key : ""));
    }

    /**
     * The custom Vulkan driver ({@link VkDrivers}) for a game that runs on Vulkan: an N64 game (its Vulkan RDP), or
     * an Xbox game whose Renderer is Vulkan (RECOMP_GPU=vulkan, Fase 1; the native side falls back to GLES when the
     * Vulkan probe fails). The driver is the game's own choice in its Options, else Settings' choice, else the
     * system driver (VkDrivers.resolve, whose key is the title ID / library key of any console): for a still
     * installed one, RECOMP_VK_DRIVER_DIR / _LIB / _ID and RECOMP_VK_HOOK_DIR are set, so the adrenotools hook
     * applies it before the Vulkan instance; otherwise all four are unset (the system Vulkan driver), also clearing
     * what a previous game of this process had. RECOMP_VK_DRIVER=system in recomp.cfg forces the system driver: for
     * an Xbox game the four stay unset here too, so it holds even where the native side would not check it (the N64
     * path is unchanged: the variables are set and its runtime honours the switch). A title profile forcing
     * RECOMP_GPU=0 (Pack.forcesOff) wins over Renderer=Vulkan, so no driver is handed over then either.
     * For every N64 game RECOMP_VK_CACHE_DIR too (VkDrivers.cacheEnv, under getCacheDir()): the compiled shaders of
     * the last start, so the next one does not compile them again. (The Xbox Vulkan renderer gets none yet.)
     * A game's own app uses its own files/vk_drivers (the driver it took from XRecomp, VkDriverShare.sync first).
     * Runs after applyGameSettings, which exported the game's own RECOMP_GPU (startEnv); Settings' global value
     * still lives only in recomp.cfg then, so effectiveGpu reads it from there.
     */
    private void applyVkDriver(boolean romLaunch, Console console) {
        String tid = romLaunch ? GameStore.launchedTitleId(this) : GameLanguage.runningTitleId(this);
        boolean n64 = console == Console.N64;
        boolean xbox = console == Console.XBOX;
        String gpu = xbox ? effectiveGpu() : null;
        boolean profileSoftware = xbox && tid != null && Pack.forcesOff(getFilesDir(), tid, RecompConfig.ENV_GPU);
        boolean xboxVulkan = xbox && !profileSoftware && gpu != null
                             && (gpu.equalsIgnoreCase(RecompConfig.GPU_VULKAN)
                                 || gpu.equalsIgnoreCase(RecompConfig.GPU_VULKAN_HAKUX));
        if ((n64 || xboxVulkan) && gameApp())   // XRecomp's choice as it is now (VkDriverShare); unchanged: nothing written
            VkDriverShare.sync(this);
        VkDrivers drivers = VkDrivers.of(this);
        boolean forceSystem = xboxVulkan && forceSystemDriver();
        VkDrivers.Driver d = n64 || (xboxVulkan && !forceSystem) ? drivers.resolve(tid) : null;
        String own = n64 || xbox ? drivers.gameChoice(tid) : null;
        List<String[]> env = new ArrayList<>(VkDrivers.runEnv(d, getApplicationInfo().nativeLibraryDir));
        env.add(VkDrivers.cacheEnv(d, n64 ? getCacheDir() : null));
        for (String[] kv : env) {
            try {
                if (kv[1] != null)
                    Os.setenv(kv[0], kv[1], true);
                else
                    Os.unsetenv(kv[0]);
            } catch (ErrnoException e) {
                Log.w(LauncherActivity.TAG, "shell: cannot set " + kv[0], e);
            }
        }
        if (n64 || xboxVulkan)
            Log.i(LauncherActivity.TAG, "shell: [DRIVER] console=" + console.id
                                        + (xboxVulkan ? " renderer=Vulkan" : "")
                                        + " selected=" + driverLabel(d)
                                        + " applied=" + (d == null ? "no (system driver)" : "yes, via libadrenotools")
                                        + (forceSystem ? " reason=RECOMP_VK_DRIVER=system" : "")
                                        + (d != null && drivers.failedLastStart(d.id) ? ", failed at the last start" : "")
                                        + (own == null ? " (as in Settings)" : " (the game's own choice)")
                                        + ", game " + tid);
        else {
            // Diag v16, updated for the Xbox Vulkan renderer: a game that does not run on Vulkan never receives
            // the custom driver, so a Turnip selection cannot change its picture. Say so in the log instead of
            // staying silent: the selection being shown in Settings is not proof it is loaded or in use.
            String renderer = !xbox ? "n/a"
                              : profileSoftware ? "software(title profile forces RECOMP_GPU=0)"
                              : RecompConfig.GPU_SOFTWARE.equals(gpu) ? "software(CPU rasteriser)"
                              : "GLES(system GL driver)";
            Log.i(LauncherActivity.TAG, "shell: [DRIVER] console=" + (tid == null && !romLaunch ? "none" : console.id)
                                        + " selected=" + driverLabel(drivers.resolve(tid))
                                        + " applied=no reason=renderer-not-vulkan"
                                        + " renderer=" + renderer + " game=" + tid);
        }
    }

    /** A driver for the [DRIVER] line: « system », or its name with id and library. */
    private static String driverLabel(VkDrivers.Driver d) {
        return d == null ? "system" : d.name + " (" + d.id + ", lib " + d.libraryName + ")";
    }

    /**
     * The Xbox game's effective RECOMP_GPU after applyGameSettings: the game's own value (exported in startEnv; its
     * « Auto » is in startEnv.overridden with no value, and recomp.cfg is skipped for it), else Settings' global
     * value from recomp.cfg, else null (Auto: OpenGL unless the title's profile asks for software).
     */
    private String effectiveGpu() {
        if (startEnv != null && startEnv.overridden.contains(RecompConfig.ENV_GPU)) {
            String v = startEnv.value(RecompConfig.ENV_GPU);
            return v == null ? null : v.trim();
        }
        File ext = GameStore.externalFilesDir(this);
        String v = ext == null ? null : RecompConfig.load(ext).get(RecompConfig.ENV_GPU);
        return v == null || v.trim().isEmpty() ? null : v.trim();
    }

    /** RECOMP_VK_DRIVER=system in recomp.cfg: the system Vulkan driver, whatever is selected (VkDrivers.ENV_FORCE). */
    private boolean forceSystemDriver() {
        File ext = GameStore.externalFilesDir(this);
        String v = ext == null ? null : RecompConfig.load(ext).get(VkDrivers.ENV_FORCE);
        return v != null && v.trim().equalsIgnoreCase(VkDrivers.SYSTEM);
    }

    /** One RECOMP_GPU value for the [RENDERER] line: unset follows the next level, « » is the runtime default. */
    private static String gpuLabel(String v) {
        if (v == null)
            return "unset";
        String t = v.trim();
        return t.isEmpty() ? "auto" : t;
    }

    /** One async-shaders value for the [SHADER] line: unset follows the next level (or the on default). */
    private static String asyncLabel(String v) {
        return v == null ? "unset" : v.trim().isEmpty() ? "default(on)" : v.trim();
    }

    /**
     * XBA-188: the game's own settings ({@link GameSettings}) over Settings' (recomp.cfg) over the runtime's defaults,
     * one code path for every console: each key the game's file sets is exported (its « default » unset and named in
     * RECOMP_CFG_SKIP, so recomp.cfg's line is ignored), every other key unset (recomp.cfg decides, nothing a previous
     * game of this process chose stays); RECOMP_LANGUAGE is the Android language when neither sets one (GameLanguage).
     * Covers what were the per-game language, widescreen / 480p, console scale / filter / resolution / frame
     * generation, controls (RECOMP_PAD_MAP, RECOMP_&lt;C&gt;_PAD_MAP) and N64 pak. One log line names the game's keys.
     * Returns the launched game's console (XBOX for an Xbox game).
     */
    private Console applyGameSettings(boolean romLaunch) {
        String tid = romLaunch ? GameStore.launchedTitleId(this) : GameLanguage.runningTitleId(this);
        Console c = romLaunch && tid != null ? Console.ofKey(tid) : Console.XBOX;
        File ext = GameStore.externalFilesDir(this);
        RecompConfig cfg = ext == null ? null : RecompConfig.load(ext);
        RecompConfig game = GameSettings.load(this, tid);
        boolean lsfg = getResources().getBoolean(R.bool.xba_lsfg);
        GameSettings.Env env = GameSettings.runEnv(c, cfg, game, Locale.getDefault(), lsfg);
        startEnv = env;
        for (String[] kv : env.vars) {
            try {
                if (kv[1] != null)
                    Os.setenv(kv[0], kv[1], true);
                else
                    Os.unsetenv(kv[0]);
            } catch (ErrnoException e) {
                Log.w(LauncherActivity.TAG, "shell: cannot set " + kv[0], e);
            }
        }
        Log.i(LauncherActivity.TAG, env.logLine((tid != null ? tid : "(no title)") + " (" + c.id + ")"));
        // v21: prove which renderer this launch uses and where it came from. A per-game RECOMP_GPU wins over
        // Settings' global one; changing only the global value then looks like the selector is broken (the
        // v20 OpenGL test still ran Vulkan this way). The native [GPUVK]/[GPUGL] line names the backend
        // actually instantiated; this line names the selection it came from.
        if (c == Console.XBOX) {
            String gpuGlobal = cfg == null ? null : cfg.get(RecompConfig.ENV_GPU);
            String gpuGame = game.get(RecompConfig.ENV_GPU);
            String gpuEff = effectiveGpu();
            boolean profileSoftware = tid != null
                    && Pack.forcesOff(getFilesDir(), tid, RecompConfig.ENV_GPU);
            String backend = profileSoftware ? "software(title profile)"
                    : gpuEff == null ? "OpenGL(auto)"
                    : gpuEff.equalsIgnoreCase(RecompConfig.GPU_VULKAN_HAKUX)
                            ? "Vulkan(HakuX)(decisao apos memoria pronta; fallback com aviso na tela)"
                    : gpuEff.equalsIgnoreCase(RecompConfig.GPU_VULKAN) || gpuEff.equalsIgnoreCase("vk")
                            ? "Vulkan"
                    : RecompConfig.GPU_SOFTWARE.equals(gpuEff) ? "software"
                    : "OpenGL";
            Log.i(LauncherActivity.TAG, "shell: [RENDERER] global=" + gpuLabel(gpuGlobal)
                                        + " game=" + gpuLabel(gpuGame)
                                        + " effective=" + gpuLabel(gpuEff)
                                        + " source=" + (gpuGame != null ? "per-game(overrides Settings)"
                                                        : gpuGlobal != null ? "Settings" : "default")
                                        + " backend=" + backend + " game=" + tid);
        }
        // Diag v18: async shader compilation, global vs this game's own vs effective (the game's key wins,
        // its « default » is on; else Settings' global; else on). One line, so a log proves the toggle's state.
        String asyncGlobal = cfg == null ? null : cfg.get(RecompConfig.ENV_ASYNC_SHADERS);
        String asyncGame = game.get(RecompConfig.ENV_ASYNC_SHADERS);
        String asyncEffective = asyncGame != null ? asyncGame : asyncGlobal;
        Log.i(LauncherActivity.TAG, "shell: [SHADER] async global=" + asyncLabel(asyncGlobal)
                                    + " game=" + asyncLabel(asyncGame)
                                    + " effective=" + ("0".equals(asyncEffective == null ? "" : asyncEffective.trim())
                                                       ? "off(sync)" : "on")
                                    + " renderer=" + (effectiveGpu() == null ? "auto" : effectiveGpu()));
        // v32: pipeline prebuild, same three-way proof (its own option, global + per-game, on by default).
        String preGlobal = cfg == null ? null : cfg.get(RecompConfig.ENV_PREBUILD_PIPELINES);
        String preGame = game.get(RecompConfig.ENV_PREBUILD_PIPELINES);
        String preEffective = preGame != null ? preGame : preGlobal;
        Log.i(LauncherActivity.TAG, "shell: [SHADER] prebuild global=" + asyncLabel(preGlobal)
                                    + " game=" + asyncLabel(preGame)
                                    + " effective=" + ("0".equals(preEffective == null ? "" : preEffective.trim())
                                                       ? "off" : "on")
                                    + " renderer=" + (effectiveGpu() == null ? "auto" : effectiveGpu()));
        return c;
    }

    /** What applyGameSettings exported, for the run's first breadcrumb. */
    private GameSettings.Env startEnv;
    /** XBA-340: the controller count, a breadcrumb when it changes. */
    private GameCrumbs.Pads pads;
    private android.hardware.input.InputManager.InputDeviceListener padListener;
    private boolean startedOnce;

    /**
     * XBA-340: the run's breadcrumbs start (console, renderer, internal resolution, controllers, how many mods), and
     * the controllers are watched from here on.
     */
    private void startCrumbs(Console console, boolean romLaunch) {
        String tid = romLaunch ? GameStore.launchedTitleId(this) : GameLanguage.runningTitleId(this);
        File ext = GameStore.externalFilesDir(this);
        int n = PadDevices.connected(this).size();
        GameCrumbs.start(this, console, startEnv, n,
                         ext == null ? 0 : GameCrumbs.enabledMods(new File(ext, "mods"), console, tid),
                         effectiveGpu());
        pads = new GameCrumbs.Pads(n);
        android.hardware.input.InputManager im =
                (android.hardware.input.InputManager)getSystemService(Context.INPUT_SERVICE);
        if (im == null)
            return;
        padListener = new android.hardware.input.InputManager.InputDeviceListener() {
            @Override public void onInputDeviceAdded(int id) { padsChanged(); }
            @Override public void onInputDeviceRemoved(int id) { padsChanged(); }
            @Override public void onInputDeviceChanged(int id) { padsChanged(); }
        };
        im.registerInputDeviceListener(padListener, new android.os.Handler(Looper.getMainLooper()));
    }

    private void padsChanged() {
        if (pads != null)
            pads.changed(this, PadDevices.connected(this).size());
    }

    /** XBA-340: memory pressure, as a breadcrumb (not the trip to the background, not a repeat). */
    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        GameCrumbs.trim(this, level);
    }

    /** RECOMP_PS1_PAD=analog in recomp.cfg: the PS1 on-screen pad gets the DualShock's two sticks. */
    private boolean ps1Analog() {
        File ext = GameStore.externalFilesDir(this);
        String v = ext == null ? null : RecompConfig.load(ext).get("RECOMP_PS1_PAD");
        return v != null && v.trim().equalsIgnoreCase("analog");
    }

    /**
     * RECOMP_STATE_RESUME for the runtime (recomp_states.h): « 1 » when « Resume where I left off » is on, so the
     * automatic slot the menu saved when the player left is loaded before the first frame (a GBA / PS1 / N64 game; an
     * Xbox title since XBA-250, whose runtime resumes the slot instead of starting the game when the slot can be
     * resumed); unset otherwise, and for a launch from the Home's « Start » (GameStore.takeFreshStart, one launch).
     */
    private void applyAutoResume() {
        boolean fresh = GameStore.takeFreshStart(this);
        boolean on = GameStore.autoResume(this) && !fresh;
        try {
            if (on)
                Os.setenv("RECOMP_STATE_RESUME", "1", true);
            else
                Os.unsetenv("RECOMP_STATE_RESUME");
        } catch (ErrnoException e) {
            Log.w(LauncherActivity.TAG, "shell: cannot set RECOMP_STATE_RESUME", e);
        }
        Log.i(LauncherActivity.TAG, "shell: resume where I left off " + (on ? "on" : fresh ? "off (Start)" : "off"));
    }

    /**
     * RECOMP_OVERLAY for the runtime (perf_overlay.c): the approved military-plate FPS counter. v32: the
     * in-game menu's « Overlay de desempenho » toggle (GameStore.perfOverlay, default off) is its one switch;
     * before, nothing exported the variable and the plate could never appear -- the simple Java pill was the
     * only counter. Who already turned the toggle on gets the plate with no further step.
     */
    private void applyPerfOverlay() {
        boolean on = GameStore.perfOverlay(this);
        try {
            Os.setenv("RECOMP_OVERLAY", on ? "1" : "0", true);
        } catch (ErrnoException e) {
            Log.w(LauncherActivity.TAG, "shell: cannot set RECOMP_OVERLAY", e);
        }
        Log.i(LauncherActivity.TAG, "shell: military-plate FPS overlay " + (on ? "on" : "off"));
    }

    /**
     * RECOMP_CHEATS_FILE for the runtime (XBA-197, {@link Cheats}): the game's cheat list,
     * files/settings/game/&lt;KEY&gt;.cheats, even before it exists (the runtime reads it once it appears, and again at
     * every change: the in-game menu's Cheats page takes effect at once). A GBA / PS1 / N64 game's key, or an Xbox
     * title's ID (XBA-241: the kernel applies its codes every vblank, src/kernel/xbox_cheats.h); unset with no game.
     */
    private void applyCheats(boolean romLaunch) {
        String tid = romLaunch ? GameStore.launchedTitleId(this) : GameLanguage.currentTitleId(this);
        File f = tid != null ? Cheats.file(getFilesDir(), tid) : null;
        try {
            if (f != null)
                Os.setenv("RECOMP_CHEATS_FILE", f.getPath(), true);
            else
                Os.unsetenv("RECOMP_CHEATS_FILE");
        } catch (ErrnoException e) {
            Log.w(LauncherActivity.TAG, "shell: cannot set RECOMP_CHEATS_FILE", e);
        }
        if (f != null) {
            Cheats c = Cheats.load(getFilesDir(), tid);
            Log.i(LauncherActivity.TAG, "shell: cheats " + c.enabledCount() + " on of " + c.list.size() + " (" + f
                                        + ")");
        }
    }

    /**
     * RECOMP_WIDESCREEN and RECOMP_480P for the runtime (XBA-134, {@link GameVideo}): « 1 » / « 0 » when the title has
     * its own choice, else unset (recomp.cfg, then off, decide), also clearing what a previous game left.
     */
    private void applyTitleVideo() {
        String tid = GameLanguage.runningTitleId(this);
        StringBuilder line = new StringBuilder("shell: title video");
        for (GameVideo.Setting s : GameVideo.Setting.values()) {
            String v = GameVideo.resolve(GameVideo.titleChoice(this, tid, s));
            try {
                if (v != null)
                    Os.setenv(s.env, v, true);
                else
                    Os.unsetenv(s.env);
            } catch (ErrnoException e) {
                Log.w(LauncherActivity.TAG, "shell: cannot set " + s.env, e);
            }
            line.append(' ').append(s.env).append('=').append(v != null ? v : "(Settings)");
        }
        Log.i(LauncherActivity.TAG, line.append(", title ").append(tid).toString());
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (startedOnce)
            GameCrumbs.pause(this, false);   // XBA-340: back on screen
        startedOnce = true;
        if (companion != null)
            companion.start();
        if (touch != null)
            touch.start();
        fpsLog.removeCallbacks(fpsTick);
        fpsLog.postDelayed(fpsTick, 10_000);
        playOnScreen(true);
        fpsLog.removeCallbacks(coverShot);
        if (coverShotKey() != null)
            fpsLog.postDelayed(coverShot, CoverArt.CAPTURE_AFTER_MS);
        if (menu != null)
            menu.onStart();
        /* The companion Presentation (shown in onStart above) takes the focus for a moment on some devices and the
         * bars came back with it: hide them again once it is up. */
        getWindow().getDecorView().postDelayed(() -> SystemBars.hide(this), 300);
    }

    @Override
    protected void onResume() {
        super.onResume();
        SystemBars.hide(this);
        if (touch != null)
            touch.closeEditor("resumed");   // never left over the game (XBA-212)
        if (menu != null)
            menu.onResume();
    }

    @Override
    protected void onStop() {
        GameCrumbs.pause(this, true);   // XBA-340: off screen (the launcher, another app, the screen off)
        fpsLog.removeCallbacks(fpsTick);
        playOnScreen(false);
        fpsLog.removeCallbacks(coverShot);
        if (companion != null)
            companion.stop();   // the panel's onDetachedFromWindow releases its buttons
        if (touch != null)
            touch.stop();       // hidden, fingers released
        overlayOff();           // and again here, whatever happened to the panel
        panel = null;
        super.onStop();
        if (menu != null)
            menu.onStop();      // after SDL's pause: a Back to launcher hands the hold to the background
    }

    // ---- Play time (XBA-206): the time the game is on screen, for the launcher's « Play time » -----------------------

    private PlayClock playClock;
    private final Runnable playBeat = new Runnable() {
        @Override
        public void run() {
            if (playClock == null)
                return;
            playClock.beat(System.currentTimeMillis());
            playClock.write(PlayClock.file(getFilesDir()));
            fpsLog.postDelayed(this, PlayClock.BEAT_MS);
        }
    };

    /** The game process starts counting (the same launcher session's count goes on: PlayClock.begin). */
    private void playBegin() {
        File f = PlayClock.file(getFilesDir());
        long now = System.currentTimeMillis();
        playClock = PlayClock.begin(PlayClock.read(f), GameStore.launchedTitleId(this), GameStore.sessionStartedAt(this),
                                    now);
        playClock.write(f);
    }

    /** The game comes on screen (onStart) or leaves it (onStop, Quit): written at once, a beat every minute between. */
    private void playOnScreen(boolean on) {
        if (playClock == null)
            return;
        long now = System.currentTimeMillis();
        fpsLog.removeCallbacks(playBeat);
        if (on) {
            playClock.resume(now);
            fpsLog.postDelayed(playBeat, PlayClock.BEAT_MS);
        } else {
            playClock.pause(now);
        }
        playClock.write(PlayClock.file(getFilesDir()));
    }

    @Override
    protected void onDestroy() {
        if (padListener != null) {
            android.hardware.input.InputManager im =
                    (android.hardware.input.InputManager)getSystemService(Context.INPUT_SERVICE);
            if (im != null)
                im.unregisterInputDeviceListener(padListener);
            padListener = null;
        }
        if (menu != null)
            menu.release();
        // Diagnostic build v5: rotate this session's log on the clean exit, so the
        // bundle never depends on the launcher's exit-info dump alone. Synchronous
        // with a bounded join: the process may be ended right after onDestroy.
        Thread rotate = new Thread(() -> {
            File f = LogProvider.gameLogFile(ShellActivity.this);
            if (LogProvider.dumpOwnLogcat(f)) {
                File last = LogProvider.lastGameLogFile(ShellActivity.this);
                try (java.io.InputStream in = new java.io.FileInputStream(f);
                     java.io.OutputStream out = new java.io.FileOutputStream(last)) {
                    byte[] b = new byte[64 * 1024];
                    for (int n; (n = in.read(b)) > 0; )
                        out.write(b, 0, n);
                } catch (java.io.IOException e) {
                    // game.log alone still carries the session
                }
            }
        }, "diag-rotate-log");
        rotate.start();
        try {
            rotate.join(8000);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        super.onDestroy();
    }

    // ---- The in-game menu's ends --------------------------------------------------------------------------------

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        if (touch != null && touch.editor != null)   // the touch layout editor (XBA-207) takes every key
            return touch.editor.key(e) || super.dispatchKeyEvent(e);
        if (touch != null)
            touch.onKey(e);   // a controller used hides the Auto on-screen pad
        if (menu != null && menu.dispatchKey(e))
            return true;
        return super.dispatchKeyEvent(e);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent e) {
        if (touch != null)
            touch.onMotion(e);
        if (menu != null && menu.dispatchMotion(e))
            return true;
        return super.dispatchGenericMotionEvent(e);
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent e) {
        boolean down = e.getActionMasked() == MotionEvent.ACTION_DOWN;
        // The touch layout editor (no menu swipe, nothing to the game), or a tap revealing a hidden pad (XBA-212).
        if (touch != null && touch.takeTouch(e, menu != null && menu.isOpen())) {
            if (down && touchDebug)
                Log.d(TouchPadView.DEBUG_TAG, "shell: down taken by the " + (touch.editor != null
                                              ? "touch layout editor" : "on-screen pad's reveal"));
            return true;
        }
        if (menu != null && menu.dispatchTouch(e)) {
            if (down && touchDebug)
                Log.d(TouchPadView.DEBUG_TAG, "shell: down taken by the menu's swipe");
            return true;
        }
        boolean r = super.dispatchTouchEvent(e);
        if (down && touchDebug)
            Log.d(TouchPadView.DEBUG_TAG, "shell: down at " + Math.round(e.getX()) + "," + Math.round(e.getY())
                                          + " to the views (" + (r ? "taken" : "not taken") + "), menu "
                                          + (menu != null && menu.isOpen() ? "open" : "closed") + ", touch controls "
                                          + (touch == null ? "none" : touch.shown() ? "shown" : "hidden"));
        return r;
    }

    /** TouchPadView.DEBUG_TAG at DEBUG (adb shell setprop log.tag.XRecompTouch DEBUG): the touch path's log. */
    private final boolean touchDebug = TouchPadView.debugOn();

    private final class MenuHost implements GameMenu.Host {
        @Override
        public void hold(boolean on) {
            try {
                MenuNative.nativeHold(on);
            } catch (UnsatisfiedLinkError e) {
                Log.w(LauncherActivity.TAG, "shell: menu: no native hold", e);
            }
        }

        @Override
        public void sendKeyToGame(KeyEvent e) {
            // Straight to SDL's handler: the focus may be on the drawer's rows at this point.
            SDLActivity.handleKeyEvent(mSurface, e.getKeyCode(), e, null);
        }

        @Override
        public void sendMotionToGame(MotionEvent e) {
            // SDL's surface handles joystick motion (SDLControllerManager): the focus may be on the drawer's rows.
            if (mSurface != null)
                mSurface.dispatchGenericMotionEvent(e);
        }

        @Override
        public void cancelGameTouch(MotionEvent e) {
            MotionEvent c = MotionEvent.obtain(e);
            c.setAction(MotionEvent.ACTION_CANCEL);
            ShellActivity.super.dispatchTouchEvent(c);
            c.recycle();
        }

        @Override
        public void releaseOverlay() {
            if (touch != null)
                touch.view.releaseAll();   // the on-screen pad: nothing held, still shown
            if (panel == null)
                return;   // no panel: its part of the overlay is off already (onStop, onDetachedFromWindow)
            panel.releaseAll();
            mixer.panel(0, 0);   // still on (a stand-in pad), nothing held
        }

        @Override
        public void restoreGameFocus() {
            if (mSurface != null)
                mSurface.requestFocus();
        }

        @Override
        public boolean fromGamepad(KeyEvent e) {
            return SDLControllerManager.isDeviceSDLJoystick(e.getDeviceId());
        }

        @Override
        public void setVolume(int percent) {
            try {
                MenuNative.nativeSetVolume(percent);
            } catch (UnsatisfiedLinkError ignored) {
            }
        }

        @Override
        public int[] stats() {
            return ShellActivity.stats();
        }

        @Override
        public boolean hasSecondScreen() {
            return DualScreen.available(ShellActivity.this, CompanionScreen.ownDisplayId(ShellActivity.this));
        }

        @Override
        public void bottomScreenChanged() {
            if (companion != null)
                companion.refresh();
        }

        @Override
        public void screenshot() {
            ShellActivity.this.screenshot();
        }

        @Override
        public void shareLog() {
            ShellActivity.this.shareLog();
        }

        @Override
        public void backToLauncher() {
            openLauncher();
        }

        @Override
        public Boolean touchShown() {
            return touch == null ? null : touch.shown();
        }

        @Override
        public void setTouchShown(boolean on) {
            if (touch != null)
                touch.force(on);
        }

        @Override
        public void menuOpened() {
            if (touch != null)
                touch.closeEditor("menu opened");
        }

        @Override
        public void editTouchLayout() {
            if (touch == null)
                return;
            hold(true);   // the game stays held while the editor is open (the menu closed and let it go)
            touch.edit(() -> {
                hold(false);
                restoreGameFocus();
            });
        }

        @Override
        public ConsolePadMap consoleMap() {
            String tid = GameStore.launchedRom(ShellActivity.this) != null
                         ? GameStore.launchedTitleId(ShellActivity.this) : null;
            if (tid == null || Console.ofKey(tid) == Console.XBOX)
                return null;
            return ConsoleControls.effective(ShellActivity.this, GameStore.externalFilesDir(ShellActivity.this), tid);
        }

        @Override
        public java.util.List<Ps1Discs.Disc> discs() {
            return ps1Discs();
        }

        @Override
        public boolean changeDisc(Ps1Discs.Disc d) {
            String spec = ps1DiscSpec(d);
            if (spec == null)
                return false;
            try {
                return MenuNative.nativePs1ChangeDisc(spec);
            } catch (UnsatisfiedLinkError e) {
                Log.w(LauncherActivity.TAG, "shell: menu: no native disc change", e);
                return false;
            }
        }

        /**
         * XBA-182 / XBA-183: a GBA, PS1 or N64 game runs, and its runtime can save states. XBA-249: an Xbox title
         * (no console ROM launched) when its runtime says states are available; else the reason is logged once.
         */
        @Override
        public boolean statesSupported() {
            boolean xbox = GameStore.launchedRom(ShellActivity.this) == null;
            String tid = !xbox ? GameStore.launchedTitleId(ShellActivity.this) : null;
            Console c = tid == null ? null : Console.ofKey(tid);
            if (!xbox && (c == null || !c.hasSaveStates()))
                return false;
            try {
                boolean on = MenuNative.nativeStatesAvailable();
                if (xbox && !on && !statesReasonLogged) {
                    statesReasonLogged = true;
                    Log.i(LauncherActivity.TAG, "shell: menu: no save states for this title: "
                                                + MenuNative.nativeStatesReason());
                }
                return on;
            } catch (UnsatisfiedLinkError e) {
                Log.w(LauncherActivity.TAG, "shell: menu: no native save states", e);
                return false;
            }
        }

        private boolean statesReasonLogged;

        /**
         * XBA-249 / XBA-250: an Xbox title's states survive the run (the automatic slot, « Resume where I left off »)
         * when its runtime can resume them in a fresh process (generated code with resume entries).
         */
        /** XBA-258: an Xbox title whose states work but whose generated code has no resume entries. */
        @Override
        public boolean resumeNeedsPrepare() {
            if (GameStore.launchedRom(ShellActivity.this) != null || !statesSupported())
                return false;
            try {
                return !MenuNative.nativeStatesResumable();
            } catch (UnsatisfiedLinkError e) {
                return false;
            }
        }

        @Override
        public boolean resumeSupported() {
            if (GameStore.launchedRom(ShellActivity.this) != null)
                return statesSupported();
            if (!statesSupported())
                return false;
            try {
                return MenuNative.nativeStatesResumable();
            } catch (UnsatisfiedLinkError e) {
                return false;
            }
        }

        /**
         * XBA-240: an Xbox title runs (no console ROM was launched; a title without a title ID too). A console ROM
         * has its row through statesSupported.
         */
        @Override
        public boolean fastForwardSupported() {
            return GameStore.launchedRom(ShellActivity.this) == null;
        }

        @Override
        public boolean xboxTitle() {
            return GameStore.launchedRom(ShellActivity.this) == null;
        }

        @Override
        public long stateTime(int slot) {
            try {
                return MenuNative.nativeStateTime(slot);
            } catch (UnsatisfiedLinkError e) {
                return 0;
            }
        }

        @Override
        public int[] stateThumb(int slot) {
            try {
                return MenuNative.nativeStateThumb(slot);
            } catch (UnsatisfiedLinkError e) {
                return null;
            }
        }

        @Override
        public int saveState(int slot) {
            try {
                return MenuNative.nativeStateSave(slot);
            } catch (UnsatisfiedLinkError e) {
                Log.w(LauncherActivity.TAG, "shell: menu: no native state save", e);
                return GameMenu.STATE_NO_GAME;
            }
        }

        @Override
        public int loadState(int slot) {
            try {
                return MenuNative.nativeStateLoad(slot);
            } catch (UnsatisfiedLinkError e) {
                Log.w(LauncherActivity.TAG, "shell: menu: no native state load", e);
                return GameMenu.STATE_NO_GAME;
            }
        }

        @Override
        public void addCheat(Console console, String key, java.util.function.Consumer<String> added) {
            CheatsUi.add(ShellActivity.this, console, key, added);
        }

        @Override
        public int[] stateEvent() {
            try {
                return MenuNative.nativeStateEvent();
            } catch (UnsatisfiedLinkError e) {
                return null;
            }
        }

        @Override
        public boolean fastForward() {
            try {
                return MenuNative.nativeFastForwardOn();
            } catch (UnsatisfiedLinkError e) {
                return false;
            }
        }

        @Override
        public void setFastForward(boolean on) {
            try {
                MenuNative.nativeFastForward(on);
            } catch (UnsatisfiedLinkError e) {
                Log.w(LauncherActivity.TAG, "shell: menu: no native fast-forward", e);
            }
        }

        @Override
        public void quit() {
            GameCrumbs.end(ShellActivity.this, "quit");   // before the native quit ends the process
            overlayOff();
            playOnScreen(false);
            if (gameApp())   // a game's own app closes: Android's home screen, not its launcher
                finishAndRemoveTask();
            try {
                MenuNative.nativeQuit();
            } catch (UnsatisfiedLinkError e) {
                finish();
            }
        }

        @Override
        public void setPicture(ConsoleVideo.Picture p) {
            try {
                MenuNative.nativeSetPicture(p.xbox, p.scale, p.filter, p.shader, p.strength, p.curvature, p.ghosting);
            } catch (UnsatisfiedLinkError e) {
                Log.w(LauncherActivity.TAG, "shell: menu: the picture cannot be changed live", e);
            }
        }

        @Override
        public void restartGame() {
            ShellActivity.this.restartGame(null);   // as the title's quick reboot: a new process, the same game
        }

        /** XBA-339: the frame the game shows, as the runtime's BMP in the cache (the caller deletes it), or null. */
        @Override
        public File captureFrame() {
            File bmp = new File(getCacheDir(), "report-shot.bmp");
            boolean ok;
            try {
                ok = CompanionNative.nativeScreenshot(bmp.getPath());
            } catch (UnsatisfiedLinkError e) {
                ok = false;
            }
            Log.i(LauncherActivity.TAG, "shell: report: frame " + (ok ? "taken" : "not available"));
            if (!ok)
                bmp.delete();
            return ok ? bmp : null;
        }

        /** XBA-339: this process's logcat, as « Share log » writes it (LogProvider.gameLogFile). */
        @Override
        public File reportLog() {
            File f = LogProvider.gameLogFile(ShellActivity.this);
            return LogProvider.dumpOwnLogcat(f) ? f : null;
        }

        @Override
        public void benchMark() {
            try {
                MenuNative.nativeBenchMark();
            } catch (UnsatisfiedLinkError e) {
                Log.w(LauncherActivity.TAG, "shell: menu: no native benchmark", e);
            }
        }

        @Override
        public boolean benchTake(java.io.File f) {
            try {
                return MenuNative.nativeBenchTake(f.getPath());
            } catch (UnsatisfiedLinkError e) {
                return false;
            }
        }

        @Override
        public void askReportText(String current, java.util.function.Consumer<String> done) {
            ProblemReport.askText(ShellActivity.this, current, done);
        }
    }

    /**
     * The launcher on top; this task (the game) stays, and the launcher's Play brings it back. A game's own app has
     * no launcher to show (docs « Straight into the game »): its task goes behind Android's home screen instead, the
     * game held as in the background, and its icon brings it back.
     */
    private void openLauncher() {
        if (gameApp()) {
            Log.i(LauncherActivity.TAG, "shell: game app: to the home screen (the game waits)");
            moveTaskToBack(true);
            return;
        }
        startActivity(new Intent(this, LauncherActivity.class)
                .setAction(LauncherActivity.ACTION_SHOW_LAUNCHER).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
    }

    /** This is a game's own app (Create an app: its one-game meta-data). */
    private boolean gameApp() {
        return TitleApp.ownTitleId(this) != null;
    }

    /**
     * Plan B (RECOMP_COMPANION_FOCUS=forward): the focusable panel takes the focus when touched, and hands its key
     * and motion events back (KeyForwarder); the game must not pause for that.
     */
    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        if (!hasFocus && companion != null && companion.holdsFocus()) {
            Log.i(LauncherActivity.TAG, "shell: focus went to the companion panel, ignored (focus=forward)");
            return;
        }
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus)
            SystemBars.hide(this);   // after SDL's own handling, which uses the old flags
    }

    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL2", "main" };
    }

    // ---- The companion panel's ends -------------------------------------------------------------------------------

    private static int[] stats() {
        try {
            return CompanionNative.nativeStats();
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
    }

    private void overlayOff() {
        mixer.off();
    }

    /** The overlay pad (input_overlay.h) through CompanionNative. */
    private static final class NativeOverlay implements OverlayMixer.Sink {
        private final boolean debug = TouchPadView.debugOn();
        private final android.content.Context context;
        private boolean failed;

        NativeOverlay(android.content.Context context) {
            this.context = context;
        }

        @Override
        public void pad(int buttons, int analogMask, int lt, int rt, int lx, int ly, int rx, int ry) {
            if (debug)
                Log.d(TouchPadView.DEBUG_TAG, String.format(Locale.ROOT, "overlay: buttons=%04x analog=%02x lt=%d rt=%d"
                                                            + " L=(%d,%d) R=(%d,%d)", buttons, analogMask, lt, rt,
                                                            lx, ly, rx, ry));
            try {
                CompanionNative.nativeOverlayPad(buttons, analogMask, lt, rt, lx, ly, rx, ry);
            } catch (UnsatisfiedLinkError e) {
                failed(e);
            }
        }

        @Override
        public void off() {
            if (debug)
                Log.d(TouchPadView.DEBUG_TAG, "overlay: off");
            try {
                CompanionNative.nativeOverlayOff();
            } catch (UnsatisfiedLinkError e) {
                failed(e);
            }
        }

        /** Once per process: the on-screen pad and the panel cannot reach the game (said, not swallowed). */
        private void failed(UnsatisfiedLinkError e) {
            if (failed)
                return;
            failed = true;
            Log.e(LauncherActivity.TAG, "shell: overlay pad: no native call, touch input cannot reach the game", e);
            try {   // said on screen too, once (XBA-212): the player would only see a pad that does nothing
                android.widget.Toast.makeText(context, R.string.TOUCH_NATIVE_FAILED, android.widget.Toast.LENGTH_LONG)
                    .show();
            } catch (RuntimeException t) {
                Log.w(LauncherActivity.TAG, "shell: overlay pad: no toast", t);
            }
        }
    }

    private final class NativeSink implements CompanionPanel.Sink {
        @Override
        public void overlay(int buttons, int analogMask) {
            mixer.panel(buttons, analogMask);
            if (touch != null)
                touch.panelShowing(true);   // never the on-screen pad while the panel is up
        }

        @Override
        public void release() {
            mixer.panelOff();
            if (touch != null)
                touch.panelShowing(false);
        }

        @Override
        public void action(int id) {
            switch (id) {
            case CompanionPanel.LAUNCHER:
                Log.i(LauncherActivity.TAG, "shell: companion: launcher");
                if (menu != null && menu.isOpen())
                    menu.close();
                openLauncher();
                break;
            case CompanionPanel.MENU:
                Log.i(LauncherActivity.TAG, "shell: companion: menu");
                if (menu != null)
                    menu.toggle("panel");
                break;
            case CompanionPanel.QUIT:
                Log.i(LauncherActivity.TAG, "shell: companion: quit (held)");
                if (menu != null)
                    menu.quitNow();         // the automatic slot first, as the menu's Quit (AND-1)
                else
                    new MenuHost().quit();
                break;
            case CompanionPanel.SCREENSHOT:
                screenshot();
                break;
            case CompanionPanel.SHARE_LOG:
                shareLog();
                break;
            default:
                break;   // PERF: the panel's own details
            }
        }
    }

    /** The launched GBA / PS1 / N64 game's key when it has no cover yet (CoverArt), else null. */
    private String coverShotKey() {
        String tid = GameStore.launchedRom(this) != null ? GameStore.launchedTitleId(this) : null;
        if (tid == null || Console.ofKey(tid) == Console.XBOX || CoverArt.load(getFilesDir(), tid) != null)
            return null;
        return tid;
    }

    /** CAPTURE_AFTER_MS into a game without a cover: a frame of it becomes its cover, until a real one comes. */
    private final Runnable coverShot = () -> {
        String key = coverShotKey();
        if (key == null || (menu != null && menu.isOpen()))
            return;
        java.io.File files = getFilesDir();
        new Thread(() -> {
            java.io.File bmp = new java.io.File(getCacheDir(), "cover-shot.bmp");
            boolean ok;
            try {
                ok = CompanionNative.nativeScreenshot(bmp.getPath());
            } catch (UnsatisfiedLinkError e) {
                ok = false;
            }
            android.graphics.Bitmap b = ok ? android.graphics.BitmapFactory.decodeFile(bmp.getPath()) : null;
            bmp.delete();
            boolean kept = CoverArt.storeShot(b, files, key);
            Log.i(LauncherActivity.TAG, "shell: cover art " + key + ": " + (kept ? "a frame of the game" : "no frame"));
        }, "cover-shot").start();
    };

    /** <external files>/screenshots/<date>.bmp, written off the UI thread; the panel says how it went. */
    private void screenshot() {
        File ext = getExternalFilesDir(null);
        File dir = new File(ext == null ? getFilesDir() : ext, "screenshots");
        String name = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date()) + ".bmp";
        File out = new File(dir, name);
        new Thread(() -> {
            boolean ok;
            try {
                ok = (dir.isDirectory() || dir.mkdirs()) && CompanionNative.nativeScreenshot(out.getPath());
            } catch (UnsatisfiedLinkError e) {
                ok = false;
            }
            boolean saved = ok;
            Log.i(LauncherActivity.TAG, "shell: companion: screenshot " + (saved ? out : "failed"));
            runOnUiThread(() -> {
                String msg = getString(saved ? R.string.PANEL_SHOT_SAVED : R.string.PANEL_SHOT_NONE, name);
                if (panel != null)
                    panel.flash(msg);
                if (menu != null)
                    menu.flash(msg, saved);
            });
        }, "screenshot").start();
    }

    /** This process's logcat (the runtime's stdout and stderr go there) into a file, shared through LogProvider. */
    private void shareLog() {
        new Thread(() -> {
            File f = LogProvider.gameLogFile(this);
            boolean ok = LogProvider.dumpOwnLogcat(f);
            runOnUiThread(() -> {
                if (!ok) {
                    flashBoth(getString(R.string.SHARE_LOG_NONE));
                    return;
                }
                android.net.Uri uri = LogProvider.gameUri(this);
                Intent send = new Intent(Intent.ACTION_SEND).setType("text/plain")
                        .putExtra(Intent.EXTRA_STREAM, uri).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                send.setClipData(android.content.ClipData.newRawUri("game.log", uri));
                try {
                    startActivity(Intent.createChooser(send, getString(R.string.SHARE_LOG)));
                } catch (ActivityNotFoundException e) {
                    flashBoth(getString(R.string.SHARE_LOG_NO_APP));
                }
            });
        }, "share-log").start();
    }

    private void flashBoth(String msg) {
        if (panel != null)
            panel.flash(msg);
        if (menu != null)
            menu.flash(msg, false);
    }

    /** Plan B: the panel's window hands its events to SDL as if they had come to this window. */
    private final class KeyForwarder implements CompanionScreen.KeyTarget {
        @Override
        public boolean forwardKey(KeyEvent e) {
            return ShellActivity.this.dispatchKeyEvent(e);
        }

        @Override
        public boolean forwardMotion(MotionEvent e) {
            // Joystick motion is not a pointer event: the window gives it to its focused view, SDL's surface.
            return ShellActivity.this.dispatchGenericMotionEvent(e);
        }
    }

    /**
     * Called by shell_main.c (SDLThread, through JNI) when default.xbe is not in the game folder (NO_GAME_DATA): the
     * picker opens naming that folder, and this activity finishes (SDL_main then gets SDL_QUIT and returns).
     */
    @SuppressWarnings("unused")
    public void openGamePicker(String gameDir) {
        GameCrumbs.end(this, "no_data");
        runOnUiThread(() -> {
            Intent i = new Intent(this, LauncherActivity.class)
                    .putExtra(LauncherActivity.EXTRA_NO_GAME_DATA, gameDir)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(i);
            finish();
        });
    }

    /**
     * Called by shell_main.c (SDLThread, through JNI) when the title pack could not be loaded (PACK_INVALID,
     * PACK_DLOPEN; pack_loader.h): the launcher opens, drops the pack and offers Prepare again, and this activity
     * finishes.
     */
    @SuppressWarnings("unused")
    public void openLauncherBadPack(String reason) {
        GameCrumbs.end(this, "bad_pack");
        runOnUiThread(() -> {
            Intent i = new Intent(this, LauncherActivity.class)
                    .putExtra(LauncherActivity.EXTRA_BAD_PACK, reason == null ? "" : reason)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(i);
            finish();
        });
    }

    /** How long titleExited waits for the UI thread to have asked for the launcher. */
    static final long TITLE_EXIT_HANDOFF_MS = 2000;

    /**
     * Called by shell_main.c (the guest thread, through JNI) when the title left by itself: HalReturnToFirmware to
     * the dashboard, an image this build cannot start, a shutdown (src/kernel/kernel_reboot.c xbox_title_exit). The
     * launcher opens saying why (LauncherActivity.EXTRA_TITLE_EXITED) and this activity finishes. Returns once that
     * is asked (at most TITLE_EXIT_HANDOFF_MS): the native side then ends this process itself (recomp_quit).
     */
    @SuppressWarnings("unused")
    public void titleExited(String why) {
        String w = why == null ? "" : why;
        Log.i(LauncherActivity.TAG, "shell: the game exited by itself (" + w + "), back to the launcher");
        GameCrumbs.end(this, "title_exit");
        openLauncherAndFinish(titleExitedIntent(this, w));
    }

    /**
     * Called by shell_main.c (the guest thread, through JNI) when the title launched another image of its disc that
     * the pack names but has not prepared yet (XBA-82, lazy; the native side wrote work/TID/image.pending and the
     * kernel the launch data). The launcher opens offering « Prepare IMAGE » (LauncherActivity.EXTRA_PREPARE_IMAGE)
     * and this activity finishes; as titleExited, the native side then ends this process.
     */
    @SuppressWarnings("unused")
    public void prepareImage(String image) {
        String img = image == null ? "" : image;
        Log.i(LauncherActivity.TAG, "shell: the game launches " + img + ", not prepared yet, back to the launcher");
        GameCrumbs.end(this, "image_launch");
        openLauncherAndFinish(prepareImageIntent(this, img));
    }

    /** The launcher, on Home offering to prepare image (a disc path, as pack.json names it). */
    static Intent prepareImageIntent(Context c, String image) {
        return new Intent(c, LauncherActivity.class)
                .putExtra(LauncherActivity.EXTRA_PREPARE_IMAGE, image == null ? "" : image)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
    }

    /** Starts the launcher with i and finishes; returns once asked (at most TITLE_EXIT_HANDOFF_MS). */
    private void openLauncherAndFinish(Intent i) {
        CountDownLatch asked = new CountDownLatch(1);
        Runnable open = () -> {
            try {
                startActivity(i);
                finish();
                overridePendingTransition(0, 0);
            } finally {
                asked.countDown();
            }
        };
        if (Looper.myLooper() == Looper.getMainLooper()) {
            open.run();
            return;
        }
        runOnUiThread(open);
        try {
            if (!asked.await(TITLE_EXIT_HANDOFF_MS, TimeUnit.MILLISECONDS))
                Log.w(LauncherActivity.TAG, "shell: the launcher was not asked within " + TITLE_EXIT_HANDOFF_MS + " ms");
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /** The launcher, on Home with the title's reason for leaving. */
    static Intent titleExitedIntent(Context c, String why) {
        return new Intent(c, LauncherActivity.class)
                .putExtra(LauncherActivity.EXTRA_TITLE_EXITED, why == null ? "" : why)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
    }

    /**
     * Called by shell_main.c (the guest thread, through JNI) when the title quick-rebooted into itself
     * (kernel_reboot.c): the launcher process ends this one and starts this activity again in a new process. The
     * native side waits to be ended.
     */
    @SuppressWarnings("unused")
    public void restartGame(String unused) {
        GameCrumbs.end(this, "restart");
        runOnUiThread(() -> {
            Log.i(LauncherActivity.TAG, "shell: quick reboot, asking the launcher to restart the game");
            startActivity(new Intent(this, LauncherActivity.class)
                    .setAction(LauncherActivity.ACTION_RESTART_GAME)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            overridePendingTransition(0, 0);
        });
    }
}
