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

# Which Ruby the game was written for, from what's in its folder (the player starts in the game's folder):
#   "1.8"  RPG Maker XP and VX (Game.rgssad / .rgss2a, .rxdata / .rvdata): Ruby 1.8
#   "1.9"  RPG Maker VX Ace (Game.rgss3a, .rvdata2): Ruby 1.9
#   "3"    games already made for mkxp-z (newer Pokemon Essentials, v19 and later: a Ruby 3 DLL beside Game.exe)
# The Ruby 1.8 changes below are made only for "1.8" games; a game made for a newer Ruby isn't changed by them.
unless defined?(KILN_RUBY)
  KILN_RUBY = begin
    if !Dir.glob("*ruby3*.dll", File::FNM_CASEFOLD).empty?
      "3"
    elsif File.exist?("Game.rgss3a") || File.exist?("Data/Scripts.rvdata2")
      "1.9"
    else
      "1.8"
    end
  rescue StandardError
    "1.8"
  end
end

# Zlib for RPG Maker games, in plain Ruby: this player's Ruby has no zlib extension, and RPG Maker XP/VX games
# (Pokemon Essentials among them) use Zlib::Inflate.inflate for their scripts and data, Zlib::Deflate.deflate for
# some of their own files, and Zlib.crc32. Only defined when the player has no Zlib of its own.
unless defined?(Zlib)
  module Zlib
    class Error < StandardError; end
    class DataError < Error; end
    class BufError < Error; end
    class StreamError < Error; end

    CRC_TABLE = (0...256).map { |n| c = n; 8.times { c = (c & 1) != 0 ? (0xEDB88320 ^ (c >> 1)) : (c >> 1) }; c }.freeze

    def self.crc32(str = nil, crc = 0)
      return 0 if str.nil?
      c = crc ^ 0xFFFFFFFF
      t = CRC_TABLE
      str.each_byte { |b| c = t[(c ^ b) & 0xFF] ^ (c >> 8) }
      c ^ 0xFFFFFFFF
    end

    def self.adler32(str = nil, adler = 1)
      return 1 if str.nil?
      a = adler & 0xFFFF; b = (adler >> 16) & 0xFFFF
      str.each_byte { |x| a += x; a -= 65521 if a >= 65521; b += a; b %= 65521 }
      (b << 16) | a
    end

    # A DEFLATE decoder (RFC 1951) for zlib streams (RFC 1950) and raw ones
    module KilnInflate
      LEN_BASE = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258].freeze
      LEN_EXTRA = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0].freeze
      DIST_BASE = [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                   4097, 6145, 8193, 12289, 16385, 24577].freeze
      DIST_EXTRA = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13].freeze
      CL_ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15].freeze

      # a Huffman table as a lookup by the next bits (least significant first): entry = symbol << 4 | code length
      def self.table(lengths)
        max = lengths.max || 0
        max = 1 if max == 0
        counts = Array.new(16, 0)
        lengths.each { |l| counts[l] += 1 }
        counts[0] = 0
        code = 0
        nxt = Array.new(16, 0)
        (1..15).each { |b| code = (code + counts[b - 1]) << 1; nxt[b] = code }
        tab = Array.new(1 << max, 0)
        lengths.each_with_index do |l, sym|
          next if l == 0
          c = nxt[l]; nxt[l] += 1
          r = 0
          l.times { r = (r << 1) | (c & 1); c >>= 1 }
          entry = (sym << 4) | l
          step = 1 << l
          i = r
          while i < tab.size
            tab[i] = entry
            i += step
          end
        end
        [tab, max]
      end

      FIXED_LIT = table(Array.new(144, 8) + Array.new(112, 9) + Array.new(24, 7) + Array.new(8, 8))
      FIXED_DIST = table(Array.new(30, 5))

      def self.run(data, raw = false) = Decoder.new(data, raw).run

      class Decoder
        def initialize(data, raw)
          @src = data.to_s.b
          @size = @src.bytesize
          @pos = 0
          @buf = 0
          @cnt = 0
          unless raw
            b0 = @src.getbyte(0) || 0; b1 = @src.getbyte(1) || 0
            raise DataError, "incorrect header check" if @size < 2 || ((b0 << 8) | b1) % 31 != 0 || (b0 & 0x0F) != 8
            @pos = 2
          end
        end

        def bits(n)
          while @cnt < n
            byte = @src.getbyte(@pos) or raise BufError, "unexpected end of data"
            @buf |= byte << @cnt
            @pos += 1
            @cnt += 8
          end
          v = @buf & ((1 << n) - 1)
          @buf >>= n
          @cnt -= n
          v
        end

        def decode(t)
          tab, max = t
          while @cnt < max
            byte = @src.getbyte(@pos)
            if byte.nil?
              break if @cnt > 0   # the last code may be shorter than the table's longest
              raise BufError, "unexpected end of data"
            end
            @buf |= byte << @cnt
            @pos += 1
            @cnt += 8
          end
          e = tab[@buf & ((1 << max) - 1)]
          l = e & 15
          raise DataError, "invalid code" if l == 0 || l > @cnt
          @buf >>= l
          @cnt -= l
          e >> 4
        end

        def run
          out = String.new(capacity: @size * 4, encoding: Encoding::BINARY)
          loop do
            final = bits(1)
            type = bits(2)
            case type
            when 0
              @buf = 0; @cnt = 0
              raise BufError, "unexpected end of data" if @pos + 4 > @size
              len = @src.getbyte(@pos) | (@src.getbyte(@pos + 1) << 8)
              @pos += 4
              raise BufError, "unexpected end of data" if @pos + len > @size
              out << @src.byteslice(@pos, len)
              @pos += len
            when 1, 2
              if type == 1
                lit = FIXED_LIT; dist = FIXED_DIST
              else
                hlit = bits(5) + 257; hdist = bits(5) + 1; hclen = bits(4) + 4
                cl = Array.new(19, 0)
                hclen.times { |i| cl[CL_ORDER[i]] = bits(3) }
                clt = KilnInflate.table(cl)
                lens = []
                while lens.size < hlit + hdist
                  sym = decode(clt)
                  if sym < 16 then lens << sym
                  elsif sym == 16
                    raise DataError, "invalid repeat" if lens.empty?
                    (3 + bits(2)).times { lens << lens[-1] }
                  elsif sym == 17 then (3 + bits(3)).times { lens << 0 }
                  else (11 + bits(7)).times { lens << 0 }
                  end
                end
                lit = KilnInflate.table(lens[0, hlit]); dist = KilnInflate.table(lens[hlit, hdist])
              end
              while true
                sym = decode(lit)
                if sym < 256
                  out << sym
                elsif sym == 256
                  break
                else
                  sym -= 257
                  raise DataError, "invalid length" if sym >= 29
                  e = LEN_EXTRA[sym]
                  len = LEN_BASE[sym] + (e > 0 ? bits(e) : 0)
                  d = decode(dist)
                  raise DataError, "invalid distance" if d >= 30
                  e = DIST_EXTRA[d]
                  back = DIST_BASE[d] + (e > 0 ? bits(e) : 0)
                  size = out.bytesize
                  raise DataError, "invalid distance too far back" if back > size
                  if back >= len
                    out << out.byteslice(size - back, len)
                  else   # the copy overlaps what it writes: the last `back` bytes repeat
                    out << (out.byteslice(size - back, back) * (len / back + 1)).byteslice(0, len)
                  end
                end
              end
            else
              raise DataError, "invalid block type"
            end
            break if final == 1
          end
          out
        end
      end
    end

    class Inflate
      def self.inflate(str) = KilnInflate.run(str.to_s)
      def initialize(window_bits = 15) = (@raw = window_bits.to_i < 0; @buf = +"".b)
      def inflate(str) = (@buf << str.to_s.b if str; str.nil? ? finish : KilnInflate.run(@buf, @raw))
      def <<(str) = (@buf << str.to_s.b; self)
      def finish = KilnInflate.run(@buf, @raw)
      def close; end
      def finished? = true
    end

    # Deflate writes the data as it is ("stored" blocks): a valid zlib stream any zlib reads, just not smaller
    class Deflate
      def self.deflate(str, _level = nil)
        s = str.to_s.b
        out = +"\x78\x01".b
        if s.empty?
          out << [1, 0, 0xFFFF].pack("Cvv")
        else
          i = 0
          while i < s.bytesize
            chunk = s.byteslice(i, 65535)
            i += chunk.bytesize
            out << [i >= s.bytesize ? 1 : 0, chunk.bytesize, chunk.bytesize ^ 0xFFFF].pack("Cvv") << chunk
          end
        end
        out << [Zlib.adler32(s)].pack("N")
      end
      def initialize(_level = nil, *_rest) = (@buf = +"".b)
      def deflate(str, _flush = nil) = (@buf << str.to_s.b; _flush == FINISH ? finish : "")
      def <<(str) = (@buf << str.to_s.b; self)
      def finish = Deflate.deflate(@buf)
      def close; end
    end

    NO_FLUSH = 0; SYNC_FLUSH = 2; FULL_FLUSH = 3; FINISH = 4
    BEST_SPEED = 1; BEST_COMPRESSION = 9; DEFAULT_COMPRESSION = -1
  end
end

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
  # Winsock: no network play (Mystery Gift, online trades); every socket call fails the way Windows reports it
  on("ws2_32", "socket") { -1 }                                    # INVALID_SOCKET
  on("ws2_32", "bind", "connect", "send", "recv", "select", "setsockopt", "closesocket", "listen", "accept",
     "sendto", "recvfrom", "shutdown", "ioctlsocket", "WSAStartup", "WSACleanup") { -1 }   # SOCKET_ERROR
  on("ws2_32", "gethostbyname", "gethostbyaddr") { 0 }             # NULL: host not found
  on("ws2_32", "WSAGetLastError") { 10050 }                        # WSAENETDOWN
  on("ws2_32", "htons", "ntohs") { |v| x = v.to_i & 0xFFFF; ((x & 0xFF) << 8) | (x >> 8) }
  # the C runtime's console reads and writes (a debug console)
  on("msvcrt", "_read", "_write") { -1 }
  # Pokemon Essentials' helper DLLs (beside Game.exe on Windows)
  on("audio", "AudioContextInitialize", "AudioContextFree", "AudioContextPlay", "AudioContextSEPlay", "AudioContextStop",
     "AudioContextFadeIn", "AudioContextFadeOut", "AudioContextSetVolume", "AudioContextIsActive",
     "AudioContextGetPosition") { 0 }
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
    return if @kiln_fake
    begin
      kiln_native_initialize(dll, func, *rest)
    rescue RuntimeError => e
      # a Windows library (or a game's helper DLL) that isn't here and has no stand-in above: games make these
      # objects as their scripts load, often for features never used, so the call answers 0 (Windows' usual
      # "failed" / NULL) instead of stopping the game; the log says which
      raise unless e.message.start_with?("Failed loading")
      name = @kiln_name
      KilnWin32.log("#{name} is not available on Android (it answers 0)")
      @kiln_fake = proc { |*| KilnWin32.log("#{name} called: answered 0"); 0 }
    end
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

  # Ruby 1.8 code that compiles but means something else now. Essentials' StringInput (its own StringIO) reads a
  # byte with @string[@pos]: an Integer in Ruby 1.8, a one-letter String now, so reading game data stops with
  # "String can't be coerced into Integer". Only that line, in a script with that class, is changed.
  def fix_meaning(code)
    return code unless code.include?("class StringInput")
    code = code.gsub(/^(\s*)ch = @string\[@pos\](\s*)$/) { "#{$1}ch = @string.getbyte(@pos)#{$2}" }
    # Marshal.load reads an IO-like object with getbyte now (Ruby 1.8 used getc): StringInput gets one, its getc
    # (a byte as a number, with the line above)
    code.sub(/^([ \t]*)class StringInput\b[^\n]*\n/) { "#{$&}#{$1}  def getbyte; getc; end\n" }
  end

  def fix_all(scripts)
    return unless scripts.is_a?(Array)
    scripts.each_with_index do |s, i|
      next unless s.is_a?(Array) && s[3].is_a?(String)
      name = format("Section%03d", i)
      code = s[3].dup.force_encoding("UTF-8")
      changed = false
      meant = KILN_RUBY == "1.8" ? fix_meaning(code) : code
      if meant != code
        code = meant
        changed = true
      end
      20.times do
        err = compiles?(code, name) or break
        better = fix(code, err, name) or break
        code = better
        changed = true
      end
      next unless changed
      s[3] = code
      KilnWin32.log("fixed old Ruby in script #{i} (#{s[1]})")
    end
  rescue StandardError => e
    KilnWin32.log("script check skipped: #{e.class}: #{e.message}")
  end
end

if KILN_RUBY == "1.8"
  # Ruby 1.8 methods that RGSS games use and Ruby 3.1 no longer has (added only where missing)
  class Hash
    alias_method :index, :key unless method_defined?(:index)
  end
  class Array
    def nitems; count { |x| !x.nil? }; end unless method_defined?(:nitems)
    def choice; sample; end unless method_defined?(:choice)
    def indexes(*i); values_at(*i); end unless method_defined?(:indexes)
    def indices(*i); values_at(*i); end unless method_defined?(:indices)
    # Ruby 1.8: an array as text is its items run together ("#{[1, 2]}" is "12"); now it's "[1, 2]"
    def to_s; join; end
  end
  class String
    def each(*a, &b); each_line(*a, &b); end unless method_defined?(:each)
  end
  class Object
    def type; self.class; end unless method_defined?(:type)
  end
  class Thread
    # Ruby 1.8's way to stop other threads running (Essentials' WeakRef and caches): RGSS games run one thread, so
    # it only needs to remember what it was set to
    unless respond_to?(:critical)
      @kiln_critical = false
      def self.critical; @kiln_critical; end
      def self.critical=(v); @kiln_critical = v; end
    end
    def self.exclusive; yield; end unless respond_to?(:exclusive)
  end

  # Ruby 1.8: a string's one character (str[i]) was its byte, a number, so games compare it with numbers
  # (Essentials: file[0]==0x47 to spot a GIF, line[0]==0xEF for a UTF-8 mark) or do sums with it. Now it's a
  # one-letter string, and those comparisons are quietly false. A one-byte string compared or added with a number
  # now acts as that byte; anything else is as before.
  module KilnByteString
    def ==(o)
      o.is_a?(Integer) ? (bytesize == 1 && getbyte(0) == o) : super
    end

    def <=>(o)
      o.is_a?(Integer) && bytesize == 1 ? getbyte(0) <=> o : super
    end

    %i[< > <= >=].each do |op|
      define_method(op) { |o| o.is_a?(Integer) && bytesize == 1 ? getbyte(0).send(op, o) : super(o) }
    end

    def +(o)
      o.is_a?(Integer) && bytesize == 1 ? getbyte(0) + o : super
    end

    def -(o)
      return getbyte(0) - o if o.is_a?(Integer) && bytesize == 1
      raise NoMethodError, "undefined method `-' for #{inspect}:String"
    end

    def &(o)
      return getbyte(0) & o if o.is_a?(Integer) && bytesize == 1
      raise NoMethodError, "undefined method `&' for #{inspect}:String"
    end

    def |(o)
      return getbyte(0) | o if o.is_a?(Integer) && bytesize == 1
      raise NoMethodError, "undefined method `|' for #{inspect}:String"
    end
  end
  String.prepend(KilnByteString)

  # Ruby 1.8 strings had no encoding. Text a game reads with Marshal.load (Essentials' messages, trainer and map
  # data, which hold "Pokemon" with an accent) arrives as raw bytes, and mixing it with the scripts' own UTF-8 text
  # stops the game ("incompatible character encodings"). Loaded text that is valid UTF-8 is marked as UTF-8;
  # anything that isn't stays raw bytes.
  module KilnMarshalText
    def kiln_wrap_marshal_proc(prc)
      return prc if prc && prc.instance_variable_defined?(:@kiln_marked)
      mark = lambda do |o|
        if o.is_a?(String) && o.encoding == Encoding::ASCII_8BIT && !o.frozen? && !o.ascii_only?
          o.force_encoding(Encoding::UTF_8)
          o.force_encoding(Encoding::ASCII_8BIT) unless o.valid_encoding?
        end
        prc ? prc.call(o) : o
      end
      mark.instance_variable_set(:@kiln_marked, true)
      mark
    end
    private :kiln_wrap_marshal_proc

    def load(source, prc = nil, **kw)
      mark = kiln_wrap_marshal_proc(prc)
      kw.empty? ? super(source, mark) : super(source, mark, **kw)
    end

    # Must be its own method (not alias_method :restore, :load): in Ruby, super inside an alias
    # looks up the original method name (:load), which recurses infinitely when a game overrides
    # Marshal.load to call Marshal.restore (as Pokemon Essentials does).
    def restore(source, prc = nil, **kw)
      mark = kiln_wrap_marshal_proc(prc)
      kw.empty? ? super(source, mark) : super(source, mark, **kw)
    end
  end
  Marshal.singleton_class.prepend(KilnMarshalText)
end
class << File
  alias_method :exists?, :exist? unless method_defined?(:exists?)
end
class << Dir
  alias_method :exists?, :exist? unless method_defined?(:exists?)
end
# Disposing a sprite, plane or window whose class never called the player's own initialize (Essentials' LargePlane
# is a Plane that keeps its own sprite and skips super, then calls super in dispose): RPG Maker let that pass, this
# player stops the game ("No instance data for variable"). There is nothing of the player's to dispose, so it passes.
module KilnUninitDispose
  def dispose
    super
  rescue Exception => e
    raise unless e.message.include?("No instance data")
    nil
  end

  def disposed?
    super
  rescue Exception => e
    raise unless e.message.include?("No instance data")
    true
  end
end
if KILN_RUBY != "3"
  %w[Plane Sprite Window Viewport Tilemap].each do |n|
    Object.const_get(n).prepend(KilnUninitDispose) if Object.const_defined?(n)
  end
end

# Ruby 1.8's proc {} made a lambda, so `return` inside one (Essentials' event handlers: "Events.onMapChange +=
# proc { return if ... }") just ended that proc. In Ruby 1.9 and later it tries to return from the method that made
# the proc, long gone by the time the event fires, and stops the game with "unexpected return". A return that has
# nowhere to go now ends the proc, as it did in RPG Maker; a proc whose method is still running is not affected.
module KilnProcReturn
  def call(*args, **kw, &blk)
    super
  rescue LocalJumpError => e
    raise unless e.reason == :return
    e.exit_value
  end

  def [](*args, **kw, &blk)
    call(*args, **kw, &blk)
  end
end
Proc.prepend(KilnProcReturn) if KILN_RUBY == "1.8"

Fixnum = Integer unless defined?(Fixnum)
Bignum = Integer unless defined?(Bignum)

# Typing a name: games read the keyboard while their text entry window is open (Essentials' Window_TextEntry_Keyboard
# and Window_MultilineTextEntry read letters key by key). On a phone the keyboard has to be on screen for that, so
# while one of those windows is open the player's text input is on, which brings up the phone's keyboard; its keys
# reach the game as key presses. The windows are defined by the game's scripts, after this one, so they're hooked
# as their class definitions finish.
module KilnTyping
  WINDOWS = %w[Window_TextEntry_Keyboard Window_MultilineTextEntry Window_TextEntry].freeze
  @open = []
  @hooked = {}

  module_function

  def available? = Input.respond_to?(:text_input=)

  def opened(w)
    return unless available?
    @open << w unless @open.include?(w)
    Input.text_input = true
  rescue StandardError => e
    KilnWin32.log("keyboard: #{e.message}")
  end

  def closed(w)
    return unless available?
    @open.delete(w)
    Input.text_input = false if @open.empty?
  rescue StandardError => e
    KilnWin32.log("keyboard: #{e.message}")
  end

  module Hook
    def initialize(*args, &blk)
      super
      KilnTyping.opened(self)
    end

    def dispose
      KilnTyping.closed(self)
      super
    end
  end

  def hook(klass)
    return if @hooked[klass]
    @hooked[klass] = true
    klass.prepend(Hook)
  end

  def watch
    return unless available?
    tp = TracePoint.new(:end) do |t|
      k = t.self
      next unless k.is_a?(Class) && WINDOWS.include?(k.name)
      hook(k)
      tp.disable if @hooked.size == WINDOWS.size
    end
    tp.enable
  end
end
KilnTyping.watch

KilnScripts.fix_all($RGSS_SCRIPTS) unless KILN_RUBY == "3"
