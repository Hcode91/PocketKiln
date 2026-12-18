// PocketKiln - which kind of GPU the phone has, for the settings that differ between them.
// Adreno (Snapdragon) has what DXVK needs and takes custom Vulkan drivers (Turnip). Mali (Tensor G1-G4, Exynos up to
// the 2100, most MediaTek Dimensity / Helio) and PowerVR (Tensor G5, some MediaTek) are tile-based GPUs whose Vulkan
// drivers have no BC (DXT) compressed textures and no clip distances, which DXVK relies on: there PC games draw with
// PocketKiln's own OpenGL ES renderers (which decode those textures themselves), and the tile-based GPU help is on
// unless the player turns it off.
// SPDX-License-Identifier: MIT
package com.hcode91.pocketkiln

import android.os.Build

object Gpu {
    enum class Kind(val label: String) { ADRENO("Adreno"), MALI("Mali"), POWERVR("PowerVR"), XCLIPSE("Xclipse"), OTHER("other") }

    private fun prop(name: String): String = try {
        Class.forName("android.os.SystemProperties").getMethod("get", String::class.java).invoke(null, name) as String
    } catch (e: Exception) { "" }

    /** The GPU family: from the graphics driver's own names, then the chip maker. */
    val kind: Kind by lazy {
        val names = listOf(prop("ro.hardware.egl"), prop("ro.hardware.vulkan"), prop("ro.board.platform"), Build.HARDWARE)
            .joinToString(" ").lowercase()
        val soc = if (Build.VERSION.SDK_INT >= 31) (Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL).lowercase() else ""
        when {
            "adreno" in names || "qcom" in names || "qti" in soc || "qualcomm" in soc -> Kind.ADRENO
            "mali" in names || "bifrost" in names || "valhall" in names -> Kind.MALI
            "powervr" in names || "img" == prop("ro.hardware.egl").lowercase() -> Kind.POWERVR
            "xclipse" in names || ("samsung" in soc && "s5e9" in soc) -> Kind.XCLIPSE
            // Tensor G1-G4 and MediaTek without the driver's name to go by: almost always Mali
            "google" in soc || "mediatek" in soc || "mt6" in names || "gs1" in names || "gs2" in names || "zuma" in names -> Kind.MALI
            else -> Kind.OTHER
        }
    }

    /** Adreno, or not known to be anything else: DXVK has what it needs, and custom drivers (Turnip, Qualcomm's)
     *  load. (A phone whose GPU isn't recognised keeps every option.) */
    val isAdreno get() = kind == Kind.ADRENO || kind == Kind.OTHER
    /** A tile-based GPU that gains from being told what needn't be kept (Mali, PowerVR). */
    val isTiled get() = kind == Kind.MALI || kind == Kind.POWERVR
    /** DXVK's BC textures and clip distances: missing on Mali and PowerVR drivers. */
    val dxvkLikely get() = kind == Kind.ADRENO || kind == Kind.XCLIPSE || kind == Kind.OTHER

    /** For the log: what was found and why. */
    fun describe(): String = "GPU: ${kind.label} (egl ${prop("ro.hardware.egl").ifEmpty { "?" }}, vulkan ${prop("ro.hardware.vulkan").ifEmpty { "?" }}, " +
        "board ${prop("ro.board.platform").ifEmpty { "?" }}" + (if (Build.VERSION.SDK_INT >= 31) ", chip ${Build.SOC_MANUFACTURER} ${Build.SOC_MODEL}" else "") + ")"
}
