#!/bin/bash
# Debian-Paket in debian:trixie bauen.
# Aufruf im Container als root: build.sh AUSGABEORDNER [armhf|arm64]
# armhf ist für den Pi Zero W (ARMv6). Kopfdateien und Bibliotheken kommen
# dafür signaturgeprüft aus Raspbian. Die armhf-Pakete von Debian sind für
# ARMv7 gebaut und laufen dort nicht. arm64 baut nur in einem arm64-Container.
set -euo pipefail
export LC_ALL=C TZ=UTC DEBIAN_FRONTEND=noninteractive
umask 022
out=$(realpath "$1")
arch=${2:-armhf}
hier=$(cd "$(dirname "$0")" && pwd)
quelle=$(cd "$hier/../../.." && pwd)
name=ebusd-weishaupt
version=$(sed -n '1s/.*(\(.*\)).*/\1/p' "$hier/changelog")
SOURCE_DATE_EPOCH=$(date -d "$(sed -n 's/^ -- .*>  //p' "$hier/changelog" | head -1)" +%s)
export SOURCE_DATE_EPOCH
case $arch in
  armhf) pakete="g++-arm-linux-gnueabihf qemu-user" ;;
  arm64) test "$(dpkg --print-architecture)" = arm64; pakete="g++ libssl-dev libmosquitto-dev" ;;
  *) exit 2 ;;
esac
apt-get update -qq
apt-get install -y -qq --no-install-recommends $pakete cmake ninja-build dpkg-dev >/dev/null
work=$(mktemp -d)
chmod 755 "$work"
cd "$work"

gemeinsam="-ffile-prefix-map=$work=. -fstack-protector-strong -D_FORTIFY_SOURCE=2"
if [[ $arch == armhf ]]; then
  s=$work/sysroot
  mkdir -p "$s/usr/lib" apt/{lists/partial,archives/partial} deb
  ln -s usr/lib "$s/lib"
  cp "$hier/raspbian-archive-keyring.gpg" apt/
  chmod -R a+rwX apt deb
  echo "deb [arch=armhf signed-by=$work/apt/raspbian-archive-keyring.gpg] http://raspbian.raspberrypi.com/raspbian trixie main" >apt/liste
  raspbian=(apt-get -qq -o "Dir::Etc::sourcelist=$work/apt/liste" -o Dir::Etc::sourceparts=- -o Dir::Etc::preferencesparts=-
    -o "Dir::State::lists=$work/apt/lists" -o "Dir::Cache=$work/apt" -o Dir::State::status=/dev/null
    -o APT::Architecture=armhf -o APT::Architectures=armhf -o APT::Update::Error-Mode=any)
  "${raspbian[@]}" update
  (cd deb && "${raspbian[@]}" download libc6 libc6-dev linux-libc-dev libgcc-s1 libgcc-14-dev libatomic1 libstdc++6 \
    libssl3t64 libssl-dev libmosquitto1 libmosquitto-dev zlib1g libzstd1)
  for d in deb/*.deb; do dpkg-deb -x "$d" "$s"; done
  d=$s/usr/lib/arm-linux-gnueabihf
  ln -sf libstdc++.so.6 "$d/libstdc++.so"
  flags="-march=armv6zk -marm -mfpu=vfp -mfloat-abi=hard -B$d/ -B$s/usr/lib/gcc/arm-linux-gnueabihf/14/ -I$s/usr/include -I$s/usr/include/arm-linux-gnueabihf -Wl,-rpath-link,$d $gemeinsam"
  pre=arm-linux-gnueabihf-
  start=(qemu-arm -cpu arm1176 -L "$s")
  ziel=(-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=arm
    -DCMAKE_C_COMPILER=${pre}gcc -DCMAKE_CXX_COMPILER=${pre}g++ -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags"
    -DCMAKE_SYSROOT="$s" -DCMAKE_LIBRARY_PATH="$d" "-DCMAKE_CROSSCOMPILING_EMULATOR=qemu-arm;-cpu;arm1176;-L;$s")
else
  pre=""
  start=()
  ziel=(-DCMAKE_C_FLAGS="$gemeinsam" -DCMAKE_CXX_FLAGS="$gemeinsam")
fi

mkdir src
tar -C "$quelle" --exclude=.git -cf - . | tar -C src -xf -
revision=${version#*+}
sed -i "/^configure_file(config.h.cmake/i set(REVISION \"${revision%%-*}\")" src/CMakeLists.txt
cmake -G Ninja -B build -S src "${ziel[@]}" -DCMAKE_EXE_LINKER_FLAGS="-Wl,-z,relro,-z,now" \
  -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON -DBUILD_TESTING=OFF
for f in MQTT SSL DIRECT_FLOAT_FORMAT CFSETSPEED; do
  grep -Eq "^#define HAVE_${f}( 1)?$" build/config.h
done
cmake --build build --target ebusd

bin=root/usr/lib/$name/ebusd
doc=root/usr/share/doc/$name
install -D -m755 build/src/ebusd/ebusd "$bin"
"${pre}strip" --strip-unneeded "$bin"
# Kein ARMv7-Code auf armhf und keine fremden Suchpfade.
if [[ $arch == armhf ]]; then
  "${pre}readelf" -A "$bin" | grep -F 'Tag_CPU_arch: v6KZ'
  "${pre}readelf" -A "$bin" | grep -F 'Tag_ABI_VFP_args: VFP registers'
fi
if "${pre}readelf" -d "$bin" | grep -E 'RPATH|RUNPATH'; then exit 1; fi
"${start[@]}" "$bin" --version | tee version
grep -Fx "ebusd 26.1.${revision%%-*}" version
mkdir -p "$doc" root/DEBIAN
install -m644 "$hier/copyright" "$doc/"
gzip -9n <"$hier/changelog" >"$doc/changelog.Debian.gz"
beschreibung=$(cat "$hier/control")
if [[ $arch == arm64 ]]; then
  beschreibung=$(sed -e "s/^Architecture: .*/Architecture: arm64/" -e "/^Suggests:/d" \
    -e "s/ für Raspberry Pi Zero W$//" -e "s/ (ARMv6 Hardfloat)/, 64 Bit,/" "$hier/control")
fi
{ echo "$beschreibung"; echo "Version: $version"; echo "Installed-Size: $(du -sk --apparent-size root/usr | cut -f1)"; } >root/DEBIAN/control
(cd root && find usr -type f -print0 | sort -z | xargs -0 md5sum >DEBIAN/md5sums)
dpkg-deb --root-owner-group -Zxz --build root "$out/${name}_${version}_${arch}.deb"
