# 64-bit iPhone games (work in progress)

Modern iPhone games are 64-bit ARM, the same instruction set as the phone's CPU. So PocketKiln runs their code
directly, with no recompiling: the player's own decrypted copy of the game's Mach-O image is loaded into memory,
and its imports are bound to PocketKiln's own versions of the iOS libraries. No game files or code are in this
repository.

The first game is **Sonic Dream Team** (Unity 2022.3, IL2CPP, Metal). All of its code is in
`Frameworks/UnityFramework.framework/UnityFramework`. Its launcher only loads that framework and calls
`[[UnityFramework getInstance] runUIApplicationMainWithArgc:argv:]`.

## Stages

1. **Loader** (`loader/macho.cpp`), done:
   - maps the image and applies rebases and binds (lazy ones too);
   - imports that aren't there yet become stubs that report their name when called;
   - sets up thread-local variables (`tlv_get_addr`) and runs the initialisers.
2. **libc++** (`runtime/cxx.cpp`), done: Apple's `std::__1` symbols are bound to the NDK's `std::__ndk1`, the same
   libc++ under another name. All 127 of Sonic Dream Team's libc++ imports are found. Known difference:
   `mbstate_t` is 128 bytes on Apple and 4 on Android, which matters for `std::fstream`.
3. **libSystem** (`runtime/libsystem.cpp`, `dispatch.cpp`, `dyld.cpp`), done. All of Sonic Dream Team's libSystem
   imports are bound. Most are bionic's own functions. Wrappers cover where Apple differs:
   - error numbers, and open, fcntl and mmap flags;
   - the stat, dirent, statvfs and jmp_buf layouts;
   - pthread static initialisers;
   - variadic arguments, which Apple passes on the stack: printf-style imports come in through a small entry that
     makes an AAPCS va_list;
   - blocks and a small libdispatch (queues, semaphores, timers).
4. **Objective-C runtime**, to do. It reads the image's own classes, selectors and categories (Apple's runtime
   layout), runs `+load`, and provides `objc_msgSend`. The system classes (NSString, NSBundle, UIApplication,
   UIView, CADisplayLink...) are implemented on top of it.
5. **C++ exceptions through game code**, to do. IL2CPP uses them for managed exceptions. The image's
   `__eh_frame` is registered with the unwinder, and its compact unwind entries (`__unwind_info`) are turned into
   DWARF FDEs.
6. **Metal on Vulkan**, to do. Unity's Metal renderer calls Metal through Objective-C, and its shaders are Metal
   source (MSL) that is translated to SPIR-V.
7. **Audio, input, files:** AudioToolbox / AVFoundation, GameController plus touch, and the app's folders.

## Testing on a PC

`tools/ios64/build_probe.sh` builds `probe` as a static Android executable, which runs under
`qemu-aarch64-static`:

    probe <UnityFramework> [list]

It loads the image, binds what the runtime has, and lists the imports still missing.
