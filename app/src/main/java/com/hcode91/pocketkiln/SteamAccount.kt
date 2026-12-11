package com.hcode91.pocketkiln

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import `in`.dragonbra.javasteam.depotdownloader.DepotDownloader
import `in`.dragonbra.javasteam.depotdownloader.IDownloadListener
import `in`.dragonbra.javasteam.depotdownloader.data.AppItem
import `in`.dragonbra.javasteam.depotdownloader.data.DownloadItem
import `in`.dragonbra.javasteam.enums.EResult
import `in`.dragonbra.javasteam.steam.authentication.AuthPollResult
import `in`.dragonbra.javasteam.steam.authentication.AuthSessionDetails
import `in`.dragonbra.javasteam.steam.authentication.IAuthenticator
import `in`.dragonbra.javasteam.steam.handlers.steamapps.License
import `in`.dragonbra.javasteam.steam.handlers.steamapps.callback.LicenseListCallback
import `in`.dragonbra.javasteam.steam.handlers.steamuser.LogOnDetails
import `in`.dragonbra.javasteam.steam.handlers.steamuser.SteamUser
import `in`.dragonbra.javasteam.steam.handlers.steamuser.callback.LoggedOnCallback
import `in`.dragonbra.javasteam.steam.steamclient.SteamClient
import `in`.dragonbra.javasteam.steam.steamclient.callbackmgr.CallbackManager
import `in`.dragonbra.javasteam.steam.steamclient.callbacks.ConnectedCallback
import `in`.dragonbra.javasteam.steam.steamclient.callbacks.DisconnectedCallback
import java.io.File
import java.security.KeyStore
import java.util.concurrent.CompletableFuture
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * The player's own Steam account, for games that are on Steam: signing in (password and Steam Guard, or a QR code
 * scanned with the Steam app) and downloading a game's Windows files from Steam, through JavaSteam (MIT).
 *
 * Signing in gives a refresh token, which is kept (encrypted with a key in the phone's keystore) so later sessions
 * sign in without the password. The password itself is never stored. Signing out forgets the token.
 *
 * Every call here blocks: run them off the main thread. Only one session is used at a time.
 */
object SteamAccount {
    class Failed(msg: String) : Exception(msg)

    /** What signing in needs from the player, asked on the main thread by the caller's UI. */
    interface Prompts {
        /** A Steam Guard code: from the Steam app ([email] null) or sent by email. Blocks; null if they cancelled. */
        fun code(email: String?, previousWasWrong: Boolean): String?
        /** The sign-in can be approved in the Steam app on their phone: tell them (doesn't block). */
        fun approveOnPhone()
        /** QR sign-in: the address to show as a QR code (again each time Steam changes it). */
        fun qr(url: String)
    }

    private const val PREFS = "steam"
    private const val KEY_ALIAS = "pocketkiln_steam"
    private const val TIMEOUT_S = 30L

    private var client: SteamClient? = null
    private var manager: CallbackManager? = null
    @Volatile private var pumping = false
    @Volatile private var connected = CountDownLatch(1)
    @Volatile private var loggedOn: CompletableFuture<EResult>? = null
    @Volatile private var licenses: CompletableFuture<List<License>>? = null
    @Volatile private var signedInAs: String? = null

    /** The account signed in on this phone, or null. */
    fun accountName(ctx: Context): String? = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString("account", null)

    fun signOut(ctx: Context) {
        ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().clear().apply()
        disconnect()
    }

    // ---------------------------------------------------------------- the connection

    @Synchronized
    private fun connect(): SteamClient {
        client?.takeIf { it.isConnected }?.let { return it }
        disconnect()
        val c = SteamClient()
        val m = CallbackManager(c)
        val latch = CountDownLatch(1)
        connected = latch
        m.subscribe(ConnectedCallback::class.java) { latch.countDown() }
        m.subscribe(DisconnectedCallback::class.java) {
            loggedOn?.complete(EResult.NoConnection)
            licenses?.completeExceptionally(Failed("Steam disconnected."))
            signedInAs = null
        }
        m.subscribe(LoggedOnCallback::class.java) { loggedOn?.complete(it.result) }
        m.subscribe(LicenseListCallback::class.java) { cb ->
            if (cb.result == EResult.OK) licenses?.complete(cb.licenseList) else licenses?.completeExceptionally(Failed("Steam didn't send the account's games (${cb.result})."))
        }
        client = c
        manager = m
        pumping = true
        Thread({ while (pumping && manager === m) runCatching { m.runWaitCallbacks(1000) } }, "steam-callbacks").apply { isDaemon = true }.start()
        c.connect()
        if (!latch.await(TIMEOUT_S, TimeUnit.SECONDS)) {
            disconnect()
            throw Failed("Couldn't reach Steam. Check the internet connection and try again.")
        }
        return c
    }

    @Synchronized
    private fun disconnect() {
        pumping = false
        runCatching { client?.disconnect() }
        client = null
        manager = null
        signedInAs = null
    }

    // ---------------------------------------------------------------- signing in

    /** Signs in with the account name and password (and a Steam Guard code if asked); returns the account name. */
    fun signInWithPassword(ctx: Context, user: String, password: String, prompts: Prompts): String {
        val c = connect()
        val details = AuthSessionDetails().apply {
            username = user
            this.password = password
            persistentSession = true
            deviceFriendlyName = "PocketKiln"
            guardData = prefs(ctx).getString("guard_$user", null)
            authenticator = authenticator(prompts)
        }
        val result = try {
            c.authentication.beginAuthSessionViaCredentials(details).get(TIMEOUT_S, TimeUnit.SECONDS).pollingWaitForResult().get()
        } catch (e: Exception) {
            throw Failed(signInMessage(e))
        }
        return finishSignIn(ctx, result)
    }

    /** Signs in by a QR code scanned with the Steam app; returns the account name. [cancel] stops it waiting. */
    fun signInWithQr(ctx: Context, prompts: Prompts): String {
        val c = connect()
        val details = AuthSessionDetails().apply {
            persistentSession = true
            deviceFriendlyName = "PocketKiln"
            authenticator = authenticator(prompts)
        }
        val result = try {
            val session = c.authentication.beginAuthSessionViaQR(details).get(TIMEOUT_S, TimeUnit.SECONDS)
            session.challengeUrlChanged = `in`.dragonbra.javasteam.steam.authentication.IChallengeUrlChanged { s -> s?.let { prompts.qr(it.challengeUrl) } }
            prompts.qr(session.challengeUrl)
            session.pollingWaitForResult().get()
        } catch (e: Exception) {
            throw Failed(signInMessage(e))
        }
        return finishSignIn(ctx, result)
    }

    /** Stops a QR sign-in that's waiting (the dialog was closed). */
    fun cancel() = disconnect()

    private fun authenticator(prompts: Prompts) = object : IAuthenticator {
        override fun getDeviceCode(previousCodeWasIncorrect: Boolean): CompletableFuture<String> =
            CompletableFuture.supplyAsync { prompts.code(null, previousCodeWasIncorrect) ?: throw Failed("Signing in was cancelled.") }
        override fun getEmailCode(email: String?, previousCodeWasIncorrect: Boolean): CompletableFuture<String> =
            CompletableFuture.supplyAsync { prompts.code(email ?: "your email", previousCodeWasIncorrect) ?: throw Failed("Signing in was cancelled.") }
        override fun acceptDeviceConfirmation(): CompletableFuture<Boolean> {
            prompts.approveOnPhone()
            return CompletableFuture.completedFuture(true)
        }
    }

    private fun signInMessage(e: Throwable): String {
        var t: Throwable = e
        while (t.cause != null && t !is Failed) t = t.cause!!
        if (t is Failed) return t.message ?: "Signing in failed."
        val m = t.message.orEmpty()
        return when {
            m.contains("InvalidPassword", true) -> "The account name or password is wrong."
            m.contains("RateLimit", true) -> "Steam has had too many sign-in attempts from here. Wait a while and try again."
            m.contains("Expired", true) || m.contains("FileNotFound", true) -> "The QR code ran out. Try again."
            else -> "Signing in failed: ${m.ifBlank { t.javaClass.simpleName }}"
        }
    }

    private fun finishSignIn(ctx: Context, r: AuthPollResult): String {
        val p = prefs(ctx).edit()
            .putString("account", r.accountName)
            .putString("token", encrypt(r.refreshToken))
        r.newGuardData?.let { p.putString("guard_${r.accountName}", it) }
        p.apply()
        logOn(r.accountName, r.refreshToken)
        return r.accountName
    }

    /** Logs the connected client on with a refresh token, and waits for the account's licences. */
    private fun logOn(account: String, refreshToken: String) {
        val c = connect()
        if (signedInAs == account) return
        val done = CompletableFuture<EResult>()
        val lic = CompletableFuture<List<License>>()
        loggedOn = done
        licenses = lic
        c.getHandler(SteamUser::class.java)!!.logOn(LogOnDetails(username = account, accessToken = refreshToken, shouldRememberPassword = true))
        val r = runCatching { done.get(TIMEOUT_S, TimeUnit.SECONDS) }.getOrElse { throw Failed("Steam didn't answer the sign-in.") }
        when (r) {
            EResult.OK -> signedInAs = account
            EResult.AccessDenied, EResult.InvalidPassword, EResult.Expired, EResult.Revoked ->
                throw Failed("Steam no longer accepts this phone's sign-in ($r). Sign in to Steam again from the menu.")
            else -> throw Failed("Steam refused the sign-in ($r).")
        }
    }

    /** Signs in with the kept token (if not already); returns the account's licences. */
    private fun session(ctx: Context): List<License> {
        val account = accountName(ctx) ?: throw Failed("Sign in to Steam first (in the menu).")
        val token = prefs(ctx).getString("token", null)?.let { decrypt(it) } ?: throw Failed("Sign in to Steam again (in the menu).")
        logOn(account, token)
        return runCatching { licenses!!.get(TIMEOUT_S, TimeUnit.SECONDS) }.getOrElse { throw Failed("Steam didn't send the account's games.") }
    }

    /** Signs in with the kept token (if not already) and runs [block] with the signed-in client. Blocks. */
    fun <T> withSession(ctx: Context, block: (SteamClient) -> T): T {
        session(ctx)
        return block(client ?: throw Failed("Steam disconnected."))
    }

    // ---------------------------------------------------------------- downloading

    /**
     * Downloads [appId]'s Windows files (English) into [dir]: 64-bit ones if [win64], 32-bit ones if not, or both if
     * null (a game PocketKiln doesn't know yet); [progress] gets 0-100. Steam's working files go in dir/.DepotDownloader,
     * which lets a download that stopped carry on where it was.
     */
    fun download(ctx: Context, appId: Int, win64: Boolean?, dir: File, progress: (Int) -> Unit) {
        val lic = session(ctx)
        dir.mkdirs()
        val dl = DepotDownloader(client!!, lic, androidEmulation = true)
        val depots = HashMap<Int, Float>()
        var failed: Throwable? = null
        dl.addListener(object : IDownloadListener {
            override fun onChunkCompleted(depotId: Int, depotPercentComplete: Float, compressedBytes: Long, uncompressedBytes: Long) {
                synchronized(depots) {
                    depots[depotId] = depotPercentComplete
                    progress((depots.values.average() * 100).toInt().coerceIn(0, 100))
                }
            }
            override fun onDownloadFailed(item: DownloadItem, error: Throwable) { failed = error }
        })
        try {
            dl.add(AppItem(appId, installToGameNameDirectory = false, installDirectory = dir.absolutePath,
                os = "windows", osArch = win64?.let { if (it) "64" else "32" }, downloadAllArchs = win64 == null, language = "english"))
            dl.finishAdding()
            dl.getCompletion().get()
        } catch (e: Exception) {
            failed = failed ?: e
        } finally {
            runCatching { dl.close() }
        }
        failed?.let { e ->
            val m = generateSequence(e) { it.cause }.mapNotNull { it.message }.firstOrNull().orEmpty()
            throw Failed(if (m.contains("access", true) || m.contains("license", true) || m.contains("not available", true))
                "This Steam account doesn't own this game, or Steam won't let it be downloaded here."
            else "The download stopped: ${m.ifBlank { e.javaClass.simpleName }}")
        }
    }

    // ---------------------------------------------------------------- the kept token, encrypted

    private fun prefs(ctx: Context) = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    private fun key(): SecretKey {
        val ks = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        (ks.getEntry(KEY_ALIAS, null) as? KeyStore.SecretKeyEntry)?.let { return it.secretKey }
        val g = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
        g.init(KeyGenParameterSpec.Builder(KEY_ALIAS, KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT)
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM).setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE).build())
        return g.generateKey()
    }

    private fun encrypt(s: String): String {
        val c = Cipher.getInstance("AES/GCM/NoPadding").apply { init(Cipher.ENCRYPT_MODE, key()) }
        return Base64.encodeToString(c.iv, Base64.NO_WRAP) + ":" + Base64.encodeToString(c.doFinal(s.toByteArray()), Base64.NO_WRAP)
    }

    private fun decrypt(s: String): String? = runCatching {
        val (iv, data) = s.split(':').let { Base64.decode(it[0], Base64.NO_WRAP) to Base64.decode(it[1], Base64.NO_WRAP) }
        val c = Cipher.getInstance("AES/GCM/NoPadding").apply { init(Cipher.DECRYPT_MODE, key(), GCMParameterSpec(128, iv)) }
        String(c.doFinal(data))
    }.getOrNull()
}
