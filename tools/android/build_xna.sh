#!/usr/bin/env bash
# What XNA indie games run on, put where the app's build picks it up:
#  - Microsoft's .NET runtime for Android (Mono, MIT licence), from its NuGet package, pinned by hash
#  - PocketKiln's own XNA (kiln/xna), compiled here with the .NET SDK's C# compiler
# None of it is kept in the repository.
#
# Usage: build_xna.sh <work folder> <native libraries out, .../arm64-v8a> <assets out>
#   DOTNET: the dotnet program (default: the one on the PATH; any SDK from 8 on)
#   XNA_NUPKG: the package, already downloaded
set -euo pipefail
cd "$(dirname "$0")/../.."
WORK=$1; LIBS=$2; ASSETS=$3
VERSION=8.0.34
SHA256=67ffefaf422ddc00b3956a4211e8d8654f79ab35a78a933ecf49e9be185b74f9
ID=microsoft.netcore.app.runtime.mono.android-arm64
DOTNET=${DOTNET:-dotnet}

mkdir -p "$WORK/$VERSION" "$LIBS" "$ASSETS/dotnet"
PKG=${XNA_NUPKG:-$WORK/$ID.$VERSION.nupkg}
[ -f "$PKG" ] || curl -fsSL --retry 5 --retry-all-errors -o "$PKG" "https://api.nuget.org/v3-flatcontainer/$ID/$VERSION/$ID.$VERSION.nupkg"
echo "$SHA256  $PKG" | sha256sum -c -
unzip -qo "$PKG" 'runtimes/*' LICENSE.TXT THIRD-PARTY-NOTICES.TXT -d "$WORK/$VERSION"
RT=$WORK/$VERSION/runtimes/android-arm64

# the runtime and what its own libraries call (no networking or cryptography: games here have no use for them)
for f in libmonosgen-2.0.so libmono-component-marshal-ilgen.so libSystem.Native.so libSystem.Globalization.Native.so; do
  cp "$RT/native/$f" "$LIBS/$f"
done
# the .NET libraries, without the big ones no console game can use
SKIP=' Microsoft.VisualBasic.Core Microsoft.VisualBasic Microsoft.CSharp System.Data.Common System.Private.DataContractSerialization
 System.Text.Encoding.CodePages System.Security.Cryptography System.Net.Http System.Text.Json System.Reflection.Metadata System.Net.Security
 System.Net.Sockets System.Net.Mail System.Net.Quic System.Net.HttpListener System.Net.Requests System.Net.WebSockets System.Net.WebSockets.Client
 System.Net.WebClient System.Threading.Tasks.Dataflow System.Transactions.Local System.Formats.Tar System.Formats.Asn1 System.Text.Encodings.Web
 System.IO.Pipes System.Net.NetworkInformation System.Net.NameResolution System.Net.Ping System.Net.Http.Json System.Diagnostics.Process
 System.IO.Compression System.IO.Compression.Brotli System.IO.Compression.ZipFile Microsoft.Win32.Registry System.IO.Packaging '
SKIP=" $(echo $SKIP) "
for f in "$RT"/native/System.Private.CoreLib.dll "$RT"/lib/net8.0/*.dll; do
  n=$(basename "$f" .dll)
  case "$SKIP" in *" $n "*) ;; *) cp "$f" "$ASSETS/dotnet/$n.dll";; esac
done

# PocketKiln's XNA: one library with all of it, and one under each of the other names games ask for (which types are
# where changed between XNA's versions), which point to the first
SDK=$("$DOTNET" --list-sdks | tail -1 | sed 's/^\([^ ]*\) \[\(.*\)\]$/\2\/\1/')
csc() {
  "$DOTNET" exec "$SDK/Roslyn/bincore/csc.dll" -nologo -noconfig -nostdlib -deterministic -optimize -unsafe -langversion:12 \
    -target:library -nowarn:CS0067,CS0414 "$@"
}
refs=()
for f in "$RT"/native/System.Private.CoreLib.dll "$RT"/lib/net8.0/System*.dll "$RT"/lib/net8.0/netstandard.dll; do refs+=("-r:$f"); done
csc "${refs[@]}" -out:"$ASSETS/dotnet/Microsoft.Xna.Framework.dll" $(ls kiln/xna/*.cs | grep -v /Forward.cs)
for n in Game Graphics Storage Xact GamerServices; do
  csc "${refs[@]}" -r:"$ASSETS/dotnet/Microsoft.Xna.Framework.dll" -out:"$ASSETS/dotnet/Microsoft.Xna.Framework.$n.dll" kiln/xna/Forward.cs
done

mkdir -p "$ASSETS/licenses"
cp "$WORK/$VERSION/LICENSE.TXT" "$ASSETS/licenses/dotnet-MIT.txt"
cp "$WORK/$VERSION/THIRD-PARTY-NOTICES.TXT" "$ASSETS/licenses/dotnet-third-party-notices.txt"
echo ".NET $VERSION and XNA: $(du -sh "$LIBS" | cut -f1) of libraries, $(du -sh "$ASSETS" | cut -f1) of assets"
