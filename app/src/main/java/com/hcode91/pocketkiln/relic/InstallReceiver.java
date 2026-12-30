package com.hcode91.pocketkiln.relic;


import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.util.Log;
import android.widget.Toast;

/** Receives the installer's progress: asks the user to confirm, then reports the result. */
public class InstallReceiver extends BroadcastReceiver {
    /** With {@link RelicLibrary#ACTION_REFRESH}: why Android didn't install the game. */
    public static final String EXTRA_ERROR = "install_error";

    /** Why a game whose own machine code is for other CPUs can't be added, in words. games: their Android names, or null. */
    static String wrongCpu(String games) {
        boolean only64 = android.os.Build.SUPPORTED_32_BIT_ABIS.length == 0;
        return (only64 ? "This game is 32-bit only, and this phone's processor only runs 64-bit apps. Android won't install it, and converting it can't change that."
                       : "This game was made for a different kind of processor, so Android won't install it on this phone. Converting it can't change that.")
                + "\n\nIt needs " + (only64 ? "a phone that still runs 32-bit apps, or a version of the game with 64-bit (arm64-v8a) code." : "a version of the game made for this phone.")
                + (games == null ? "" : "\n\nMade for: " + games + "\nThis phone: " + String.join(", ", android.os.Build.SUPPORTED_ABIS));
    }

    private static String reason(int status, String detail) {
        if (detail != null && detail.contains("NO_MATCHING_ABIS")) return wrongCpu(null);
        if (status == PackageInstaller.STATUS_FAILURE_ABORTED) return "The install was cancelled.";
        if (status == PackageInstaller.STATUS_FAILURE_CONFLICT)
            return "Another copy of this game is installed with a different signature. Uninstall that one first (its saves go with it), then add the game again.\n\n" + detail;
        if (status == PackageInstaller.STATUS_FAILURE_STORAGE) return "There isn't enough free space to install it.\n\n" + detail;
        return "Android didn't install it" + (detail != null ? ": " + detail : ".");
    }

    @Override
    public void onReceive(Context ctx, Intent intent) {
        int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
        if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
            @SuppressWarnings("deprecation")
            Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (confirm != null) {
                confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                ctx.startActivity(confirm);
            }
            return;
        }
        String error = null;
        if (status == PackageInstaller.STATUS_SUCCESS) {
            Toast.makeText(ctx, "Game installed – it's in your library now.", Toast.LENGTH_LONG).show();
        } else {
            String detail = intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
            Log.w("PocketKiln", "install failed: status " + status + ", " + intent.getStringExtra(PackageInstaller.EXTRA_PACKAGE_NAME) + ": " + detail);
            error = reason(status, detail);
            Toast.makeText(ctx, error, Toast.LENGTH_LONG).show();
        }
        ctx.sendBroadcast(new Intent(RelicLibrary.ACTION_REFRESH).setPackage(ctx.getPackageName()).putExtra(EXTRA_ERROR, error));
    }
}
