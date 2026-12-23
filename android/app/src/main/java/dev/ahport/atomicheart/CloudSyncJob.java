package dev.ahport.atomicheart;

import android.app.ActivityManager;
import android.app.job.JobInfo;
import android.app.job.JobParameters;
import android.app.job.JobScheduler;
import android.app.job.JobService;
import android.content.ComponentName;
import android.content.Context;

import java.io.File;
import java.io.IOException;
import java.util.List;

/**
 * Uploads the saves of a session in the background, as Steam does when a game closes on a PC, whether or not
 * the launcher comes back. GameActivity schedules it each time the game goes to the background; Android runs
 * it once the Thor is online, and it is retried (exponential backoff) while the game is still being played,
 * while there is no connection, or when Steam Cloud fails.
 *
 * Upload only: the game's process may still be alive with its saves loaded, so nothing is downloaded and
 * conflicts are left for the launcher, which asks which copy to keep.
 */
public class CloudSyncJob extends JobService {
    static final int JOB_ID = 668580_1;
    /** Present while GameActivity is in front (written by the game's process). */
    static final String GAME_ACTIVE = ".game_active";
    static final String PREF_RESULT = "cloud_background_result";
    static final String PREF_RESULT_AT = "cloud_background_result_at";

    static void schedule(Context c, long delayMs) {
        JobScheduler js = c.getSystemService(JobScheduler.class);
        if (js == null) return;
        JobInfo job = new JobInfo.Builder(JOB_ID, new ComponentName(c, CloudSyncJob.class))
                .setRequiredNetworkType(JobInfo.NETWORK_TYPE_ANY)
                .setMinimumLatency(delayMs)
                .setBackoffCriteria(30_000, JobInfo.BACKOFF_POLICY_EXPONENTIAL)
                .build();
        try {
            js.schedule(job);
        } catch (RuntimeException e) {   // never let this take the game down while it pauses
            android.util.Log.w("AtomicHeartPort", "background save upload not scheduled", e);
        }
    }

    static boolean gameProcessAlive(Context c) {
        ActivityManager am = c.getSystemService(ActivityManager.class);
        List<ActivityManager.RunningAppProcessInfo> ps = am == null ? null : am.getRunningAppProcesses();
        if (ps != null) for (ActivityManager.RunningAppProcessInfo p : ps)
            if ((c.getPackageName() + ":game").equals(p.processName)) return true;
        return false;
    }

    /** The game is in front and being played (its saves may be written right now). */
    static boolean gameInFront(Context c) {
        File flag = new File(new File(c.getExternalFilesDir(null), "user"), GAME_ACTIVE);
        return flag.exists() && gameProcessAlive(c);
    }

    @Override public boolean onStartJob(JobParameters params) {
        new Thread(() -> jobFinished(params, run()), "cloud-upload").start();
        return true;
    }

    @Override public boolean onStopJob(JobParameters params) {
        return true;   // stopped (connection lost...): try again later
    }

    /** @return true to be retried later */
    private boolean run() {
        if (gameInFront(this)) return true;                 // still playing: upload once the session pauses or ends
        File user = new File(getExternalFilesDir(null), "user");
        if (!CloudSync.deviceChangedSinceSync(user)) return false;
        String token = SteamOwnership.refreshToken(this);
        if (token == null || !SteamOwnership.isClientToken(token)) return false;   // not signed in: nothing to do
        try {
            CloudSync.Result r = CloudSync.sync(this, SteamOwnership.account(this), token, SteamOwnership.APP_ID, user,
                    null, true, (what, done, total) -> { });
            String msg = r.conflicts.isEmpty()
                    ? getString(R.string.cloud_background_uploaded, r.uploaded)
                    : getString(R.string.cloud_background_conflicts, r.uploaded, r.conflicts.size());
            getSharedPreferences(Launcher.PREFS, MODE_PRIVATE).edit()
                    .putString(PREF_RESULT, msg).putLong(PREF_RESULT_AT, System.currentTimeMillis()).apply();
            return false;
        } catch (IOException e) {
            return true;                                    // offline, Steam busy, a save being written: retry
        }
    }
}
