package com.hcode91.pocketkiln

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test
import java.io.File
import java.nio.file.Files

class GameDetectTest {
    // a minimal PE header: MZ, e_lfanew at 0x3C, "PE\0\0" then the machine
    private fun exe(f: File, machine: Int, size: Int = 0x200) {
        val b = ByteArray(size)
        b[0] = 'M'.code.toByte(); b[1] = 'Z'.code.toByte()
        b[0x3C] = 0x80.toByte()
        b[0x80] = 'P'.code.toByte(); b[0x81] = 'E'.code.toByte()
        b[0x84] = (machine and 0xFF).toByte(); b[0x85] = (machine shr 8).toByte()
        f.writeBytes(b)
    }
    private fun dir(): File = Files.createTempDirectory("detect").toFile()

    @Test fun unityIl2cpp64IsTriedWithItsDlls() {
        val d = dir()
        exe(File(d, "Cats.exe"), 0x8664)
        exe(File(d, "UnityCrashHandler64.exe"), 0x8664, 0x4000)
        exe(File(d, "UnityPlayer.dll"), 0x8664)
        exe(File(d, "GameAssembly.dll"), 0x8664)
        exe(File(d, "baselib.dll"), 0x8664)
        File(d, "Cats_Data").mkdir()
        val f = GameDetect.detect(d)!!
        assertEquals("Unity (IL2CPP, 64-bit)", f.engine)
        val c = f.config!!
        assertEquals("Cats.exe", c.getString("exe"))
        assertEquals("win64-x64", c.getString("platform"))
        assertEquals(3, c.getJSONArray("modules").length())
        assertEquals("mouse", c.getString("touch_layout"))
    }

    @Test fun unityMonoIsExplained() {
        val d = dir()
        exe(File(d, "Game.exe"), 0x8664)
        File(d, "Game_Data/Managed").mkdirs()
        val f = GameDetect.detect(d)!!
        assertEquals("Unity (Mono)", f.engine)
        assertNull(f.config)
    }

    @Test fun gameMaker64UsesDataWin() {
        val d = dir()
        exe(File(d, "Runner.exe"), 0x8664)
        File(d, "data.win").writeText("x")
        val c = GameDetect.detect(d)!!.config!!
        assertEquals("win64-x64", c.getString("platform"))
        assertEquals("data.win", c.getJSONArray("requires").getString(0))
    }

    @Test fun otherExesGoByTheirKind() {
        val d = dir()
        exe(File(d, "small.exe"), 0x8664)
        exe(File(d, "Game.exe"), 0x14c, 0x1000)
        exe(File(d, "unins000.exe"), 0x14c, 0x8000)
        val c = GameDetect.detect(d)!!.config!!
        assertEquals("Game.exe", c.getString("exe"))
        assertEquals("win32-x86", c.getString("platform"))
    }

    @Test fun noExeIsNothing() {
        val d = dir()
        File(d, "readme.txt").writeText("x")
        assertNull(GameDetect.detect(d))
    }

    // a thin 32-bit ARM Mach-O: header, then (optionally) one LC_ENCRYPTION_INFO
    private fun macho(f: File, cpu: Int, sub: Int, cryptid: Int? = null) {
        val b = java.nio.ByteBuffer.allocate(0x100).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        b.putInt(0xFEEDFACE.toInt()).putInt(cpu).putInt(sub).putInt(2).putInt(if (cryptid != null) 1 else 0).putInt(20).putInt(0)
        if (cryptid != null) b.putInt(0x21).putInt(20).putInt(0x1000).putInt(0x1000).putInt(cryptid)
        f.writeBytes(b.array())
    }
    private fun app(name: String, plist: String = ""): File = File(dir(), "$name.app").apply { mkdirs(); if (plist.isNotEmpty()) File(this, "Info.plist").writeText(plist) }

    @Test fun oldIphoneGameIsTried() {
        val a = app("Glide", "<plist><dict><key>CFBundleExecutable</key><string>glide</string>" +
            "<key>CFBundleIdentifier</key><string>com.example.glide</string><key>CFBundleDisplayName</key><string>Glide</string></dict></plist>")
        macho(File(a, "glide"), 12, 6)
        val f = GameDetect.detectIos(a)
        assertEquals("iPhone (ARMv6)", f.engine)
        val c = f.config!!
        assertEquals("glide", c.getString("exe"))
        assertEquals("com.example.glide", c.getString("bundle_id"))
        assertEquals("Glide (trying)", c.getString("title"))
        assertEquals("iphone-armv6", c.getString("platform"))
    }

    @Test fun encryptedOrArm64IphoneAppsAreExplained() {
        val a = app("Locked")
        macho(File(a, "Locked"), 12, 9, cryptid = 1)
        assertNull(GameDetect.detectIos(a).config)
        val b = app("New")
        File(b, "New").writeBytes(java.nio.ByteBuffer.allocate(32).order(java.nio.ByteOrder.LITTLE_ENDIAN).putInt(0xFEEDFACF.toInt()).array())
        val f = GameDetect.detectIos(b)
        assertEquals("iPhone (64-bit)", f.engine)
        assertNull(f.config)
    }

    @Test fun realGameIfPresent() {
        val d = File("/tmp/cats/app-2977660")
        if (!d.isDirectory) return
        val f = GameDetect.detect(d)
        assertNotNull(f)
        println("detected: ${f!!.engine} -> ${f.config}")
    }
}
