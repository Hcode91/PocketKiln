# PocketKiln: Windows call stand-ins for RPG Maker XP / VX / VX Ace games (written for RPG Pocket too).
#
# Many RGSS games (Pokemon Essentials ones especially) call Windows directly through Win32API: to find their window,
# read the keyboard, read Game.ini, copy memory. On Android there is no Windows, and the player's Win32API
# (mkxp-z's MiniFFI) tries to load the Windows library and fails ("Failed loading kernel32"). This script runs before
# the game's own scripts (mkxp.json "preloadScript") and answers the calls RGSS games commonly make the way Windows
# would: one game window the size of the game screen, keys from the player's keyboard state (the on-screen buttons
# send real key presses), Game.ini values, and "not available" for extras (GIF and screenshot helper DLLs, the
# console, the registry, MCI video). Any other call still goes to the player's own Win32API, unchanged.
#
# The player's own Input methods are kept here before the game can replace them (Essentials redefines
# Input.pressex? and Input.update in Ruby on top of these Windows calls).

module KilnWin32
  WINDOW = 0x10000   # the one game window
  THREAD = 571       # the thread that owns it (same answer from GetCurrentThreadId and GetWindowThreadProcessId)

  NATIVE_PRESSEX = Input.method(:pressex?)
  NATIVE_INPUT_UPDATE = Input.method(:update)

  @toggle = Array.new(256, 0)
  @was_down = Array.new(256, false)
  @warned = {}

  module_function

  def log(msg)
    return if @warned[msg]
    @warned[msg] = true
    $stderr.puts("[PocketKiln] #{msg}") rescue nil
  end

  # writes bytes into a game's buffer string in place (the game reads the buffer afterwards)
  def put(buf, bytes, at = 0)
    return unless buf.is_a?(String)
    bytes = bytes.b
    n = [bytes.bytesize, buf.bytesize - at].min
    n.times { |i| buf.setbyte(at + i, bytes.getbyte(i)) } if n > 0
  end

  def screen_w; (Graphics.width rescue 640); end
  def screen_h; (Graphics.height rescue 480); end

  # whether a Windows virtual key is held, from the player's own key state
  def down?(vk)
    case vk
    when 0x10 then down?(0xA0) || down?(0xA1)   # Shift (either)
    when 0x11 then down?(0xA2) || down?(0xA3)   # Ctrl
    when 0x12 then down?(0xA4) || down?(0xA5)   # Alt
    when 0...256 then (NATIVE_PRESSEX.call(vk) rescue false) ? true : false
    else false
    end
  end

  # Windows' keyboard state byte: high bit while held, low bit flips at each press
  def key_byte(vk)
    d = down?(vk)
    @toggle[vk] ^= 1 if d && !@was_down[vk]
    @was_down[vk] = d
    (d ? 0x80 : 0) | @toggle[vk]
  end

  def ini_value(file, section, key, default)
    path = file.to_s.tr("\\", "/")
    path = File.join(Dir.pwd, path) unless path.start_with?("/")
    path = File.expand_path(path)
    if File.file?(path)
      current = nil
      File.foreach(path, mode: "rb") do |line|
        line = line.force_encoding("UTF-8").scrub("").strip
        if line =~ /\A\[(.*)\]\z/
          current = $1.strip
        elsif current && current.casecmp?(section.to_s) && line.include?("=")
          k, v = line.split("=", 2)
          return v.strip if k.strip.casecmp?(key.to_s)
        end
      end
    end
    default.to_s
  rescue StandardError
    default.to_s
  end

  def screenshot(path)
    bmp = Graphics.snap_to_bitmap
    bmp.to_file(path.to_s.tr("\\", "/"))
    bmp.dispose
    1
  rescue StandardError
    0
  end

  # [dll, function] (lower case, no ".dll") => proc taking the call's arguments
  CALLS = {}
  def self.on(dll, *names, &blk); names.each { |n| CALLS["#{dll}/#{n.downcase}"] = blk }; end

  # --- kernel32 ---
  on("kernel32", "GetCurrentThreadId") { THREAD }
  on("kernel32", "GetCurrentProcess") { -1 }
  on("kernel32", "GetCurrentProcessId") { THREAD }
  on("kernel32", "GetLastError") { 0 }
  on("kernel32", "SetPriorityClass") { 1 }
  on("kernel32", "GetUserDefaultLangID", "GetUserDefaultLCID", "GetSystemDefaultLangID") { 0x0409 }
  on("kernel32", "GetUserGeoID") { 244 }
  on("kernel32", "LoadLibrary", "LoadLibraryA", "LoadLibraryW") { 0 }   # helper DLLs aren't there
  on("kernel32", "FreeLibrary") { 1 }
  on("kernel32", "GetPrivateProfileString", "GetPrivateProfileStringA") do |section, key, default, buf, size, file|
    v = KilnWin32.ini_value(file, section, key, default).b
    size = size.to_i
    v = v[0, [size - 1, 0].max] if size > 0
    KilnWin32.put(buf, v + "\0")
    v.bytesize
  end
  on("kernel32", "GetPrivateProfileInt", "GetPrivateProfileIntA") do |section, key, default, file|
    (Integer(KilnWin32.ini_value(file, section, key, default.to_s), exception: false) || default).to_i
  end
  on("kernel32", "WritePrivateProfileString", "WritePrivateProfileStringA", "WriteProfileString", "WriteProfileStringA") { 1 }
  on("kernel32", "RtlMoveMemory") do |dest, src, len|
    # string to string copies work; raw memory addresses (reading Ruby's or RGSS's own memory) can't, so leave them
    if dest.is_a?(String) && src.is_a?(String)
      KilnWin32.put(dest, src.b[0, len.to_i])
    else
      KilnWin32.log("RtlMoveMemory with a memory address is not available")
    end
    0
  end
  on("kernel32", "GetSystemPowerStatus") do |buf|
    KilnWin32.put(buf, [1, 128, 255, 0, -1, -1].pack("CCCCll"))   # on mains power, no battery figures
    1
  end
  on("kernel32", "FormatMessage", "FormatMessageA") { 0 }
  on("kernel32", "AllocConsole", "CreateConsoleScreenBuffer", "SetConsoleActiveScreenBuffer", "SetConsoleScreenBufferSize",
     "SetConsoleTitle", "SetConsoleTitleA", "WriteConsole", "WriteConsoleA", "ReadConsole", "ReadConsoleA", "FreeConsole") { 0 }

  # --- user32 ---
  on("user32", "FindWindow", "FindWindowA") { WINDOW }
  on("user32", "FindWindowEx", "FindWindowExA") { |parent, after, *| after.to_i == 0 ? WINDOW : 0 }
  on("user32", "GetForegroundWindow", "GetActiveWindow", "GetFocus") { WINDOW }
  on("user32", "GetWindowThreadProcessId") do |hwnd, pid|
    KilnWin32.put(pid, [THREAD].pack("l"))
    THREAD
  end
  on("user32", "GetClientRect", "GetWindowRect") do |hwnd, rect|
    KilnWin32.put(rect, [0, 0, KilnWin32.screen_w, KilnWin32.screen_h].pack("l4"))
    1
  end
  on("user32", "SetWindowPos", "MoveWindow", "ShowWindow", "SetWindowText", "SetWindowTextA", "SetWindowLong",
     "SetWindowLongA", "UpdateWindow", "SetForegroundWindow") { 1 }
  on("user32", "GetSystemMetrics") do |n|
    case n.to_i
    when 0, 16 then KilnWin32.screen_w   # screen / full-screen client width
    when 1, 17 then KilnWin32.screen_h
    else 0
    end
  end
  on("user32", "GetAsyncKeyState", "GetKeyState") do |vk|
    vk = vk.to_i & 0xFF
    KilnWin32.down?(vk) ? -32768 : 0   # high bit set while held (a signed SHORT, as Windows returns it)
  end
  on("user32", "GetKeyboardState") do |buf|
    KilnWin32.put(buf, (0...256).map { |vk| KilnWin32.key_byte(vk) }.pack("C*"))
    1
  end
  on("user32", "MapVirtualKey", "MapVirtualKeyA") { 0 }
  on("user32", "ToUnicode", "ToAscii") { 0 }   # games then read letters and numbers by their keys
  on("user32", "GetCursorPos") do |pos|
    x = (Input.mouse_x rescue 0).to_i
    y = (Input.mouse_y rescue 0).to_i
    KilnWin32.put(pos, [x, y].pack("ll"))
    1
  end
  on("user32", "ScreenToClient", "ClientToScreen") { 1 }   # the cursor is already in game coordinates
  on("user32", "SetCapture") { WINDOW }
  on("user32", "ReleaseCapture") { 1 }
  on("user32", "ShowCursor") { 0 }
  on("user32", "SendMessage", "SendMessageA", "PostMessage", "PostMessageA") { 0 }
  on("user32", "PeekMessage", "PeekMessageA") { 0 }
  on("user32", "RegisterHotKey", "UnregisterHotKey") { 1 }

  # --- other Windows libraries ---
  on("gdi32", "AddFontResource", "AddFontResourceA", "RemoveFontResource", "RemoveFontResourceA") { 0 }
  on("advapi32", "GetUserName", "GetUserNameA") { 0 }
  on("advapi32", "RegOpenKeyEx", "RegOpenKeyExA", "RegQueryValueEx", "RegQueryValueExA", "RegCreateKeyEx",
     "RegCreateKeyExA", "RegSetValueEx", "RegSetValueExA") { 2 }   # ERROR_FILE_NOT_FOUND
  on("advapi32", "RegCloseKey") { 0 }
  on("shell32", "SHGetKnownFolderPath") { 0x80070002 }   # not found: games use their own folder
  on("shell32", "SHGetSpecialFolderLocation") { 0x80070002 }
  on("shell32", "SHGetPathFromIDList", "SHGetPathFromIDListA") { 0 }
  on("shell32", "ShellExecute", "ShellExecuteA") { 0 }
  on("ole32", "CoTaskMemFree") { 0 }
  on("winmm", "mciSendString", "mciSendStringA") { 263 }   # MCIERR_INVALID_DEVICE_NAME: no MCI video or MIDI
  on("winmm", "mciGetErrorString", "mciGetErrorStringA") { 0 }
  on("winmm", "waveOutGetNumDevs") { 0 }
  on("winmm", "waveOutOpen", "waveOutPrepareHeader", "waveOutWrite", "waveOutUnprepareHeader", "waveOutClose",
     "waveOutSetVolume", "waveOutReset") { 2 }   # MMSYSERR_BADDEVICEID
  # Pokemon Essentials' helper DLLs (beside Game.exe on Windows)
  on("gif", "GifToPngFiles", "GifToPngFilesInMemory", "CopyDataString", "FreeDataString") { 0 }
  on("rubyscreen", "TakeScreenshot") { |path| KilnWin32.screenshot(path) }
  on("rubyscreen", "SwapRgb") { 0 }

  def lookup(dll, func)
    d = File.basename(dll.to_s.tr("\\", "/")).downcase.sub(/\.dll\z/, "")
    CALLS["#{d}/#{func.to_s.downcase}"]
  end
end

class MiniFFI
  alias_method :kiln_native_initialize, :initialize
  alias_method :kiln_native_call, :call

  def initialize(dll, func, *rest)
    @kiln_fake = KilnWin32.lookup(dll, func)
    @kiln_name = "#{dll}!#{func}"
    kiln_native_initialize(dll, func, *rest) unless @kiln_fake
  end

  def call(*args)
    args = args[0] if args.length == 1 && args[0].is_a?(Array)
    return @kiln_fake.call(*args) if @kiln_fake
    kiln_native_call(*args)
  end

  def Call(*args)
    call(*args)
  end
end

# The player's raw key state is refreshed by its own Input.update. Games that replace Input.update in Ruby (as
# Essentials does) never call it, so it's run once a frame from Graphics.update while the game's version isn't it.
module Graphics
  class << self
    alias_method :kiln_native_graphics_update, :update
    def update(*args)
      if Input.method(:update) != KilnWin32::NATIVE_INPUT_UPDATE
        KilnWin32::NATIVE_INPUT_UPDATE.call rescue nil
      end
      kiln_native_graphics_update(*args)
    end
  end
end

# Windows folders some games look up; on Android the game's own folder is used
ENV["TEMP"] ||= Dir.pwd
ENV["TMP"] ||= Dir.pwd

# ---------------------------------------------------------------------------------------------------------------
# Old Ruby syntax. RPG Maker XP games were written for Ruby 1.8; the player runs Ruby 3.1, which refuses a few old
# forms outright, so the game stops before it starts (Pokemon Essentials games have all three):
#   "when 0:"                     -> "when 0 then"
#   "break" outside a loop        -> "return" (Ruby 1.8 only failed when it was reached)
#   \x80 to \xff in a regex      -> \u0080 to \u00ff
# The player has already unpacked the game's scripts into $RGSS_SCRIPTS (each entry's text at index 3) when this
# runs, and runs that text afterwards. Each script is compiled here first; a script that doesn't compile has its
# failing lines fixed in place. Scripts that compile are left exactly as they are.
module KilnScripts
  module_function

  def compiles?(code, name)
    RubyVM::InstructionSequence.compile(code, name)
    nil
  rescue SyntaxError => e
    e.message
  end

  # fixes the lines a syntax error names; nil if nothing could be fixed
  def fix(code, message, name)
    lines = code.lines
    changed = false
    message.to_s.scan(/^#{Regexp.escape(name)}:(\d+): (.*)$/) do |num, what|
      i = num.to_i - 1
      next if i < 0 || i >= lines.length
      line = lines[i]
      fixed =
        if what.include?("Invalid break")
          line.sub(/\bbreak\b/, "return")
        elsif what.include?("unexpected ':'") && line =~ /\bwhen\b/
          line.sub(/(\bwhen\s+[^:#\n]*[^:\s])\s*:(?!:)/) { "#{$1} then" }
        elsif what.include?("invalid multibyte escape")
          line.gsub(/\\x([89a-fA-F][0-9a-fA-F])/) { "\\u00#{$1}" }
        else
          line
        end
      if fixed != line
        lines[i] = fixed
        changed = true
      end
    end
    changed ? lines.join : nil
  end

  def fix_all(scripts)
    return unless scripts.is_a?(Array)
    scripts.each_with_index do |s, i|
      next unless s.is_a?(Array) && s[3].is_a?(String)
      name = format("Section%03d", i)
      code = s[3].dup.force_encoding("UTF-8")
      changed = false
      20.times do
        err = compiles?(code, name) or break
        better = fix(code, err, name) or break
        code = better
        changed = true
      end
      next unless changed
      s[3] = code
      KilnWin32.log("fixed old Ruby syntax in script #{i} (#{s[1]})")
    end
  rescue StandardError => e
    KilnWin32.log("script check skipped: #{e.class}: #{e.message}")
  end
end

# Ruby 1.8 methods that RGSS games use and Ruby 3.1 no longer has (added only where missing)
class Hash
  alias_method :index, :key unless method_defined?(:index)
end
class Array
  def nitems; count { |x| !x.nil? }; end unless method_defined?(:nitems)
end
class String
  def each(*a, &b); each_line(*a, &b); end unless method_defined?(:each)
end
class Object
  def type; self.class; end unless method_defined?(:type)
end

KilnScripts.fix_all($RGSS_SCRIPTS)
