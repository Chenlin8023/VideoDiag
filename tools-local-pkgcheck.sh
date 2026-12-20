#!/bin/bash
# 本地打包结构验证（clang19，产物仅供检查，禁止装机）
set -u
export THEOS="$HOME/theos"
export PATH="$THEOS/bin:$PATH"
cd "$HOME/videodiag_syntaxcheck" || exit 1
make clean >/dev/null 2>&1 || true
rm -rf .theos packages
TC19="$HOME/tc19/linux/iphone/bin"
make package FINALPACKAGE=1 \
  TARGET_CC="$TC19/clang" TARGET_CXX="$TC19/clang++" TARGET_LD="$TC19/clang++" \
  TARGET_CODESIGN="$TC19/ldid" >/tmp/vdpack.log 2>&1
echo "pkg-rc=$?"
tail -6 /tmp/vdpack.log
echo "--- deb content ---"
DEB=$(ls -1t packages/*.deb 2>/dev/null | head -1)
if [ -n "$DEB" ]; then
  rm -rf /tmp/vdcheck && mkdir -p /tmp/vdcheck
  dpkg-deb -R "$DEB" /tmp/vdcheck
  find /tmp/vdcheck -type f | sed 's|/tmp/vdcheck||'
  echo "--- postinst perms ---"
  ls -l /tmp/vdcheck/DEBIAN/postinst /tmp/vdcheck/DEBIAN/prerm
  echo "--- postinst CRLF check (expect no CR) ---"
  head -1 /tmp/vdcheck/DEBIAN/postinst | od -c | head -2
  echo "--- videodiagd entitlements (must contain no-sandbox + platform-application) ---"
  "$TC19/ldid" -e /tmp/vdcheck/usr/libexec/videodiagd 2>&1 | head -20
fi
