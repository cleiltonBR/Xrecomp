package fr.adserver.xrecomp;

import android.content.Context;

/**
 * How a game is prepared (v19, Cleilton's rule): COMPLETE is the default -- one Prepare builds
 * everything (every image of the disc, -O2), and nothing is left for background improvement
 * rounds afterwards. QUICK is only ever an explicit choice in Settings: default.xbe first,
 * the other images on demand, self-healing rounds in the background as before.
 *
 * <p>The mode travels with the job (PrepareProtocol Status/Job/queue) and lands in pack.json
 * ("prepare_mode" + "complete"), so an old queue entry or an old pack -- made before the field
 * existed -- reads as quick, never as complete.
 */
final class PrepareMode {
    static final String COMPLETE = "complete";
    static final String QUICK = "quick";
    static final String PREF = "prepare_mode";

    private PrepareMode() {
    }

    /** The player's choice; complete unless they explicitly chose quick. */
    static String mode(Context c) {
        return QUICK.equals(GameStore.prefs(c).getString(PREF, COMPLETE)) ? QUICK : COMPLETE;
    }

    static boolean complete(Context c) {
        return COMPLETE.equals(mode(c));
    }

    static boolean setComplete(Context c, boolean complete) {
        return GameStore.prefs(c).edit().putString(PREF, complete ? COMPLETE : QUICK).commit();
    }

    /** A mode as read from a status/queue/pack file: anything but "complete" is quick. */
    static String norm(String m) {
        return COMPLETE.equals(m) ? COMPLETE : QUICK;
    }
}
