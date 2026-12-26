#!/usr/bin/env bash
# Finds Claude Code on this computer, checks that it can be patched, and patches it with minibun.
#
#   examples/patch-claude-code.sh                    patch it in place, after making a backup
#   examples/patch-claude-code.sh --check            only say whether it can be patched
#   examples/patch-claude-code.sh --output FILE      leave it alone, and write a patched copy
#   examples/patch-claude-code.sh --restore          put the backup back
#
# Options: --claude FILE     the Claude Code executable, instead of looking for it
#          --minibun FILE    the minibun executable, instead of building it (this needs cmake and a C++ compiler)
#
# Claude Code updates replace the patched file. Run this again after an update.
set -euo pipefail

readonly MIN_VERSION=2.0.44      # the oldest one that minibun was tested with
readonly GOOD_VERSION=2.1.340    # older ones save much less memory
readonly MIN_KERNEL=5.11         # for "syscall user dispatch". Without it, minibun can't free much.
readonly MIN_MACOS=13.3          # what minibun is compiled for
readonly TRIAL_SECONDS=8         # long enough for minibun to compress an idle Claude Code
readonly ALREADY_PATCHED=3       # result of make_patched

fail() {
  echo "error: $*" >&2
  exit 1
}
at_least() { # version minimum
  [[ "$(printf '%s\n' "$1" "$2" | sort -V | head -n 1)" == "$2" ]]
}
is_mac() { [[ "$(uname -s)" == Darwin ]]; }
# Runs a command with a time limit in seconds, after which it is killed with exit code $KILLED.
if is_mac; then
  readonly TIME_LIMIT=(perl -e 'alarm shift; exec @ARGV; exit 127') KILLED=142
else
  readonly TIME_LIMIT=(timeout -s KILL) KILLED=137
fi
# Runs a command without the user's settings, account or network services.
isolated() {
  env -i HOME="$work" PATH="$PATH" TERM=xterm-256color DISABLE_AUTOUPDATER=1 \
    CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC=1 "$@"
}

find_claude() {
  local candidate
  for candidate in "$(type -P claude || true)" "$HOME/.local/bin/claude" "$HOME/.claude/local/claude" \
    /opt/homebrew/bin/claude /usr/local/bin/claude /usr/bin/claude /opt/claude-code/bin/claude; do
    if [[ -n "$candidate" && -x "$candidate" ]]; then
      readlink -f "$candidate"
      return
    fi
  done
  fail "can't find Claude Code. Give its location with --claude FILE."
}

check_system() {
  local kernel macos
  case "$(uname -s) $(uname -m)" in
    "Linux x86_64") ;;
    "Darwin arm64")
      macos="$(sw_vers -productVersion)"
      at_least "$macos" "$MIN_MACOS" || fail "this needs macOS $MIN_MACOS or later, and this is $macos"
      return
      ;;
    *) fail "minibun works on x64 Linux and on Macs with Apple Silicon only" ;;
  esac
  kernel="$(uname -r | grep -oE '^[0-9]+\.[0-9]+')"
  at_least "$kernel" "$MIN_KERNEL" || fail "this needs Linux $MIN_KERNEL or later, and this is $kernel"
}

# Sets $version.
check_claude() {
  [[ -f "$claude" && -r "$claude" ]] || fail "can't read $claude"
  local start
  start="$(head -c 4 "$claude" | od -An -tx1 | tr -d ' \n')"
  [[ "$start" == 7f454c46 || "$start" == cffaedfe ]] ||
    fail "$claude is a script, not the native version of Claude Code. 'claude install' installs that one."
  local answer
  answer="$(isolated "${TIME_LIMIT[@]}" 30 "$claude" --version 2>/dev/null)" || fail "$claude doesn't run"
  [[ "$answer" =~ ^([0-9]+\.[0-9]+\.[0-9]+)\ \(Claude\ Code\) ]] || fail "$claude is not Claude Code"
  version="${BASH_REMATCH[1]}"
  echo "Found Claude Code $version: $claude"
  at_least "$version" "$MIN_VERSION" || fail "version $version is too old. This needs $MIN_VERSION or later."
  at_least "$version" "$GOOD_VERSION" || echo "Note: versions before $GOOD_VERSION save much less memory."
}

# Sets $minibun.
get_minibun() {
  if [[ -z "$minibun" ]]; then
    command -v cmake >/dev/null || fail "cmake is missing. Install it, or give the location of minibun with --minibun FILE."
    local source build log="$work/build.log"
    source="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
    build="$work/build"
    echo "Building minibun..."
    if ! { cmake -S "$source" -B "$build" -DBUNS= && cmake --build "$build" --target minibun -j; } >"$log" 2>&1; then
      tail -n 20 "$log" >&2
      fail "can't build minibun"
    fi
    minibun="$build/minibun"
  fi
  [[ -x "$minibun" ]] || fail "can't run $minibun"
}

# Writes the patched version to $1. minibun itself checks that the file is a compiled Bun program it can handle.
make_patched() {
  local problem
  if problem="$("$minibun" "$claude" "$1" 2>&1)"; then return; fi
  if [[ "$problem" == *"already patched"* ]]; then return "$ALREADY_PATCHED"; fi
  fail "it can't be patched: ${problem#error: }"
}

# Only the terminal around it was stopped. It must be gone before its folder is removed, or it creates that again.
stop_trial() {
  local pid
  pid="$(cat "$work/pid" 2>/dev/null)" || return 0
  while kill -KILL "$pid" 2>/dev/null; do sleep 0.1; done
}
# Starts the patched version, and leaves it idle for a while: problems show up once memory is compressed.
try_patched() {
  local answer code=0
  answer="$(isolated "${TIME_LIMIT[@]}" 30 "$1" --version 2>/dev/null)" || fail "the patched version doesn't start"
  [[ "$answer" == "$version (Claude Code)" ]] || fail "the patched version gives a wrong answer: $answer"
  if ! command -v script >/dev/null; then
    echo "Note: 'script' is missing (package util-linux), so the longer trial is skipped."
    return
  fi
  echo "Trying the patched version for $TRIAL_SECONDS seconds..."
  mkdir -p "$work/empty"
  # The input stays open but silent: at its end, or with something to read, Claude Code would not be idle.
  local start=$SECONDS run="echo \$\$ >'$work/pid'; exec '$1'"
  local terminal=(script -qefc "$run" /dev/null)
  if is_mac; then terminal=(script -q /dev/null /bin/sh -c "$run"); fi
  (cd "$work/empty" && isolated SHELL=/bin/sh "${TIME_LIMIT[@]}" "$TRIAL_SECONDS" "${terminal[@]}" \
    < <(exec sleep "$((TRIAL_SECONDS + 1))") >"$work/trial.log" 2>&1) || code=$?
  local lasted=$((SECONDS - start))
  stop_trial
  # It must still be running at the end, so the time limit has to be what stopped it.
  if ((code != KILLED || lasted < TRIAL_SECONDS)); then
    grep -aoE "minibun: [a-z' ]+" "$work/trial.log" >&2 || true
    fail "the patched version stopped by itself after $lasted seconds"
  fi
}

# Backups are kept away from Claude Code's own folders, which it cleans up.
backup_path() {
  echo "${XDG_STATE_HOME:-$HOME/.local/state}/minibun/${claude//\//%}"
}
checksum() {
  if is_mac; then shasum -a 256; else sha256sum; fi
}
same_as_recorded() { # The file is still the one that was patched, not an update.
  [[ -f "$1.patched.sha256" && "$(checksum <"$claude")" == "$(cat "$1.patched.sha256")" ]]
}

# Replaces $claude with file $1 in one step, so it may be running, and is never half written.
replace_claude() {
  local owner mode
  if is_mac; then
    owner="$(stat -f %u:%g "$claude")" mode="$(stat -f %Lp "$claude")"
  else
    owner="$(stat -c %u:%g "$claude")" mode="$(stat -c %a "$claude")"
  fi
  chown "$owner" "$1" 2>/dev/null || true
  chmod "$mode" "$1"
  mv -f "$1" "$claude"
}
new_file_beside_claude() {
  [[ -w "$(dirname "$claude")" ]] || fail "no permission to change $claude. Try sudo, or --output FILE."
  beside="$(mktemp "$(dirname "$claude")/.minibun.XXXXXX")"
}

restore() {
  local backup
  backup="$(backup_path)"
  [[ -f "$backup" ]] || fail "there is no backup of $claude"
  same_as_recorded "$backup" || fail "$claude has changed since it was patched, probably by an update. Nothing to restore."
  new_file_beside_claude
  cp "$backup" "$beside"
  replace_claude "$beside"
  rm -f "$backup" "$backup.patched.sha256"
  echo "Restored: $claude"
}
patch_in_place() { # the patched version
  local backup
  backup="$(backup_path)"
  new_file_beside_claude
  mkdir -p "$(dirname "$backup")"
  cp "$claude" "$backup"
  cp "$1" "$beside"
  checksum <"$beside" >"$backup.patched.sha256"
  replace_claude "$beside"
  echo "Patched: $claude"
  echo "Backup:  $backup (--restore puts it back)"
  echo "Sessions that are already running keep using the old version. MINIBUN=0 claude turns minibun off once."
}

main() {
  mode=patch output="" claude="" minibun="" version="" beside=""
  while (($#)); do
    case "$1" in
      --check) mode=check ;;
      --restore) mode=restore ;;
      --output | --claude | --minibun)
        (($# > 1)) || fail "$1 needs a file"
        printf -v "${1#--}" %s "$2"
        shift
        ;;
      -h | --help)
        sed -n '2,/^set /{/^set /d;s/^# \{0,1\}//;p;}' "${BASH_SOURCE[0]}"
        return
        ;;
      *) fail "unknown option $1. Try --help." ;;
    esac
    shift
  done

  work="$(mktemp -d)"
  trap 'rm -rf "$work"; [[ -z "$beside" ]] || rm -f "$beside"' EXIT
  check_system
  claude="$(if [[ -n "$claude" ]]; then readlink -f "$claude"; else find_claude; fi)"
  if [[ "$mode" == restore ]]; then
    restore
    return
  fi

  check_claude
  get_minibun
  local result=0
  make_patched "$work/claude" || result=$?
  if ((result == ALREADY_PATCHED)); then
    echo "It is already patched."
    return
  fi
  ((result == 0)) || exit "$result"
  try_patched "$work/claude"
  if [[ "$mode" == check ]]; then
    echo "It can be patched."
  elif [[ -n "$output" ]]; then
    cp "$work/claude" "$output"
    echo "Patched copy: $output"
  else
    patch_in_place "$work/claude"
  fi
}

main "$@"
