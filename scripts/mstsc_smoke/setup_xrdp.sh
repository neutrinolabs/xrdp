#!/bin/sh
#
# Build and configure xrdp and xorgxrdp for the mstsc smoke test.
#
# Runs as root inside the WSL distribution on the GitHub Windows runner.
#
# Usage: setup_xrdp.sh <source dir> [port] [xorgxrdp git ref]
#
set -eux

SRC="$1"
PORT="${2:-3390}"
XORGXRDP_REF="${3:-devel}"
BUILD=/root/xrdp-src
XORGXRDP_BUILD=/root/xorgxrdp-src
XRDP_LOG=/tmp/xrdp-smoke.log
SESMAN_LOG=/tmp/xrdp-sesman-smoke.log
TEST_USER=smoke

# --- xrdp ---------------------------------------------------------------
# Building on the Windows filesystem (/mnt/...) is slow under WSL, so
# build from a copy on the Linux filesystem.
rm -rf "$BUILD"
mkdir -p "$BUILD"
cp -a "$SRC"/. "$BUILD"/
cd "$BUILD"

./bootstrap
./configure --prefix=/usr/local --sysconfdir=/etc --localstatedir=/var
make -j"$(nproc)"
make install
ldconfig

# --- xorgxrdp -----------------------------------------------------------
rm -rf "$XORGXRDP_BUILD"
git clone --depth 1 --branch "$XORGXRDP_REF" \
    https://github.com/neutrinolabs/xorgxrdp.git "$XORGXRDP_BUILD"
cd "$XORGXRDP_BUILD"
git log -1 --format='xorgxrdp %H %s'
./bootstrap
PKG_CONFIG_PATH=/usr/local/lib/pkgconfig ./configure
make -j"$(nproc)"
make install

# --- configuration ------------------------------------------------------
# xrdp reads the certificate and keys after it switches to runtime_user,
# and make install creates them readable by root only
getent group xrdp >/dev/null || groupadd --system xrdp
getent passwd xrdp >/dev/null || \
    useradd --system -g xrdp -d /nonexistent -s /usr/sbin/nologin xrdp
chown root:xrdp /etc/xrdp/key.pem /etc/xrdp/rsakeys.ini
chmod 640 /etc/xrdp/key.pem /etc/xrdp/rsakeys.ini
chmod 644 /etc/xrdp/cert.pem
mkdir -p /var/run/xrdp
chown xrdp:xrdp /var/run/xrdp

# Listen on a port other than 3389, which belongs to Windows, and log to
# known files at INFO, which run_mstsc.ps1 reads to decide the result.
sed -i \
    -e "s/^port=3389\$/port=$PORT/" \
    -e "s|^LogFile=.*|LogFile=$XRDP_LOG|" \
    -e "s/^LogLevel=.*/LogLevel=INFO/" \
    -e "s/^EnableSyslog=.*/EnableSyslog=false/" \
    /etc/xrdp/xrdp.ini
grep -q "^port=$PORT\$" /etc/xrdp/xrdp.ini

# Run the Xorg binary itself rather than the Debian wrapper, which only
# lets console users start a server
sed -i \
    -e "s|^param=Xorg\$|param=/usr/lib/xorg/Xorg|" \
    -e "s|^LogFile=xrdp-sesman.log\$|LogFile=$SESMAN_LOG|" \
    -e "s/^EnableSyslog=.*/EnableSyslog=false/" \
    /etc/xrdp/sesman.ini
grep -q "^param=/usr/lib/xorg/Xorg\$" /etc/xrdp/sesman.ini

# The WSL kernel may not let pam_loginuid set the login uid, which is
# not what this test is about
sed -i -e 's/^session\s\+required\s\+pam_loginuid.so/session optional pam_loginuid.so/' \
    /etc/pam.d/xrdp-sesman

for f in "$XRDP_LOG" "$SESMAN_LOG"; do
    rm -f "$f"
    touch "$f"
    chmod 666 "$f"
done

# The test user. run_mstsc.ps1 sets its password, and mstsc logs in with
# it. Its session is an xterm, which the test looks for.
getent passwd "$TEST_USER" >/dev/null || useradd -m -s /bin/sh "$TEST_USER"
cat > /home/$TEST_USER/startwm.sh <<'EOF'
#!/bin/sh
xsetroot -solid '#205080' || :
exec xterm -geometry 100x30+60+60 -title 'xrdp smoke session'
EOF
chmod 755 /home/$TEST_USER/startwm.sh
chown $TEST_USER:$TEST_USER /home/$TEST_USER/startwm.sh

/usr/local/sbin/xrdp --version
ls -l /usr/lib/xorg/modules/libxorgxrdp.so /usr/lib/xorg/modules/drivers/xrdpdev_drv.so
