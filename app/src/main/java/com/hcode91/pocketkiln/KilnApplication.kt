package com.hcode91.pocketkiln

import android.app.Application
import android.content.Context

class KilnApplication : Application() {
    override fun attachBaseContext(base: Context) {
        super.attachBaseContext(base)
        // An imported backup goes in here, before the screens or services open anything. Games run in processes of
        // their own, which also start here: only the app's main one does this.
        if (getProcessName() == packageName) AppBackup.applyPending(this)
    }
}
