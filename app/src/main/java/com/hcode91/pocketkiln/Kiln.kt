package com.hcode91.pocketkiln

/** Bridge to the native kiln core (x86 analyser now, recompiler later). */
object Kiln {
    init {
        System.loadLibrary("pocketkiln")
    }

    fun interface ProgressListener {
        fun onProgress(phase: String, done: Long, total: Long)
    }

    /** Analyses a Windows x86 executable. Writes report.json and functions.tsv into [outDir]; returns the report. */
    @JvmStatic
    external fun analyse(exePath: String, outDir: String, listener: ProgressListener?): String
}
