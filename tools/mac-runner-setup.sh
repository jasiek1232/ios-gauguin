#!/bin/bash
# Set up a Mac as the self-hosted GitHub Actions runner "gauguin-mac" for
# jasiek1232/ios-gauguin (the xnu, turnip, metal2, gpu-test and ios-tools
# workflows). Run it on the Mac as your normal user (not root):
#
#   bash mac-runner-setup.sh
#
# Safe to run again: every step checks whether it is already done. It asks for
# your password (sudo) only to accept the Xcode licence, install the Kernel
# Debug Kit and stop the Mac sleeping on power; the runner itself never uses sudo.
#
# Two Apple downloads need your Apple ID, so do them in a browser first and
# leave them in ~/Downloads (the script stops and tells you if one is missing):
#   https://developer.apple.com/download/all/?q=Xcode%2016.4
#     -> Xcode_16.4.xip
#   https://developer.apple.com/download/all/?q=Kernel%20Debug%20Kit%2013.5
#     -> Kernel_Debug_Kit_13.5_build_22G74.dmg
set -euo pipefail

REPO=jasiek1232/ios-gauguin
NAME=gauguin-mac
RUNNER_VERSION=2.339.0
RUNNER_SHA256=663c02b9a236af59c56083952e19e0e8a92db6118f6dd6bb57f65bb40085d1a0   # osx-arm64, from the release notes
RUST=1.98.0
XCODE=/Applications/Xcode_16.4.app
XCODE_XIP=$HOME/Downloads/Xcode_16.4.xip
KDK=/Library/Developer/KDKs/KDK_13.5_22G74.kdk
KDK_DMG=$HOME/Downloads/Kernel_Debug_Kit_13.5_build_22G74.dmg
RUNNER_DIR=$HOME/actions-runner

step() { printf '\n\033[1m==> %s\033[0m\n' "$*"; }
die() { printf '\n\033[31mSTOP: %s\033[0m\n' "$*" >&2; exit 1; }

[ "$(uname -s)" = Darwin ] || die "run this on the Mac"
[ "$(uname -m)" = arm64 ] || die "this script is for Apple Silicon (uname -m = arm64); an Intel Mac needs the osx-x64 runner"
[ "$(id -u)" != 0 ] || die "run it as your normal user, not with sudo"
free_gb=$(df -g "$HOME" | awk 'NR==2 {print $4}')
[ "$free_gb" -ge 40 ] || die "only ${free_gb} GB free in your home volume; the builds need about 40 GB"

step "Homebrew"
if ! command -v brew >/dev/null 2>&1 && [ ! -x /opt/homebrew/bin/brew ]; then
	/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
fi
eval "$(/opt/homebrew/bin/brew shellenv)"
grep -q 'brew shellenv' "$HOME/.zprofile" 2>/dev/null || echo 'eval "$(/opt/homebrew/bin/brew shellenv)"' >> "$HOME/.zprofile"
brew install gh jq gum bash cmake ninja bison flex glslang llvm

step "GitHub login"
gh auth status >/dev/null 2>&1 || gh auth login
gh api "repos/$REPO" --jq .full_name >/dev/null || die "gh cannot see $REPO"

step "Rust $RUST (rustup)"
if ! command -v rustup >/dev/null 2>&1 && [ ! -x "$HOME/.cargo/bin/rustup" ]; then
	curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain none --no-modify-path
fi
export PATH=$HOME/.cargo/bin:$PATH
rustup toolchain install "$RUST" --profile minimal -t aarch64-apple-ios
rustc +"$RUST" --version

step "Xcode 16.4 at $XCODE"
if [ ! -d "$XCODE" ]; then
	[ -f "$XCODE_XIP" ] || die "download Xcode_16.4.xip (link at the top of this script) into ~/Downloads, then run the script again"
	tmp=$(mktemp -d)
	echo "unpacking $XCODE_XIP (takes a while)..."
	(cd "$tmp" && xip -x "$XCODE_XIP")
	mv "$tmp/Xcode.app" "$XCODE"
	rmdir "$tmp"
fi
export DEVELOPER_DIR=$XCODE/Contents/Developer
xcodebuild -version
if ! xcodebuild -checkFirstLaunchStatus >/dev/null 2>&1 || ! xcodebuild -license check >/dev/null 2>&1; then
	echo "accepting the Xcode licence (sudo):"
	sudo env DEVELOPER_DIR="$DEVELOPER_DIR" xcodebuild -license accept
	sudo env DEVELOPER_DIR="$DEVELOPER_DIR" xcodebuild -runFirstLaunch
fi
xcrun --sdk iphoneos --show-sdk-path
xcrun --find iig

step "Kernel Debug Kit 13.5 (22G74)"
if [ ! -d "$KDK" ]; then
	[ -f "$KDK_DMG" ] || die "download Kernel_Debug_Kit_13.5_build_22G74.dmg (link at the top of this script) into ~/Downloads, then run the script again"
	hdiutil attach -nobrowse "$KDK_DMG"
	echo "installing the KDK (sudo):"
	sudo installer -pkg "/Volumes/Kernel Debug Kit/KernelDebugKit.pkg" -target /
	hdiutil detach "/Volumes/Kernel Debug Kit"
fi
ls -d "$KDK"

step "GitHub Actions runner $RUNNER_VERSION in $RUNNER_DIR"
mkdir -p "$RUNNER_DIR"
cd "$RUNNER_DIR"
if [ ! -x ./config.sh ]; then
	tgz=actions-runner-osx-arm64-$RUNNER_VERSION.tar.gz
	curl -fL -o "$tgz" "https://github.com/actions/runner/releases/download/v$RUNNER_VERSION/$tgz"
	echo "$RUNNER_SHA256  $tgz" | shasum -a 256 -c -
	tar xzf "$tgz"
	rm "$tgz"
fi
# What the runner's jobs see: Homebrew, rustup's cargo, Xcode 16.4
cat > .env <<EOF
LANG=en_US.UTF-8
DEVELOPER_DIR=$DEVELOPER_DIR
EOF
echo "PATH=$HOME/.cargo/bin:/opt/homebrew/bin:/opt/homebrew/sbin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin" > .path
if [ ! -f .runner ]; then
	token=$(gh api -X POST "repos/$REPO/actions/runners/registration-token" --jq .token)
	./config.sh --unattended --url "https://github.com/$REPO" --token "$token" \
		--name "$NAME" --labels "$NAME" --work _work --replace
fi

step "Runner service (starts at login)"
if ./svc.sh status 2>/dev/null | grep -q "not installed"; then
	./svc.sh install
fi
./svc.sh stop >/dev/null 2>&1 || true
./svc.sh start
./svc.sh status

step "Keep the Mac awake on power while it builds"
sudo pmset -c sleep 0
pmset -g | grep -E '^ *sleep' || true

step "Done"
gh api "repos/$REPO/actions/runners" --jq '.runners[] | "\(.name): \(.status) \(if .busy then "busy" else "idle" end) [\([.labels[].name] | join(", "))]"'
echo
echo "The runner '$NAME' should show as online/idle above. Tell Claude, which then points the workflows at it."
