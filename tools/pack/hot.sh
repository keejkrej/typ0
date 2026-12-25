#!/bin/sh
# The packed program for macOS unpacks its code when it first runs, so what runs first is kept together. hot.txt lists those functions in groups
# with an empty line between: options that answer and leave; the first screen; typing and leaving; a first prompt. A function that is missing in
# the list costs some time at its first call. A name that the program does not have is an error, unless it ends in a hash, which changes with types.
# usage: hot.sh record             makes the list again, after changes to the code: builds typ0, starts it in many ways, writes hot.txt
#        hot.sh order ORDER_FILE    prints the order file with the groups first
#        hot.sh pages PROGRAM       prints the pages where the groups end, for the packer
#        hot.sh list PROGRAM        prints the list that `record` writes
set -eu
here="$(dirname "$0")"
hot="$here/hot.txt"
names='
    # The name without the hashes and numbers that change with the code.
    function plain(name) {
        sub(/\.[0-9]+$/, "", name)
        sub(/\$[0-9a-f]+$/, "", name)
        if (hashed(name)) name = substr(name, 1, RSTART - 1)
        sub(/^_blood\$(app_)?/, "", name)
        return name
    }
    function hashed(name) { return match(name, /_[0-9a-f]+$/) && RLENGTH > 20 }
'

if [ "$1" = record ]; then
    RECORD=1 exec "$here/../build.sh"
elif [ "$1" = list ]; then
    work="$(mktemp -d)"
    trap 'rm -rf "$work"' EXIT
    nm -n "$2" | awk 'NF == 3 && $2 ~ /[tT]/ && $3 !~ /^(ltmp|__mh_)/ { print $3, $1 }' > "$work/symbols"
    cc -std=gnu11 -O2 -Wall -Wextra -o "$work/record" "$here/record.c"
    cp "$2" "$work/program"
    strip "$work/program" 2>/dev/null
    LAUNCHER_FLAGS=-DRECORD "$here/pack.sh" macos "$work/program" "$work/recorder" ""
    "$work/record" "$work/recorder" "$work/symbols" > "$work/ran"
    awk "$names"'
        # Signal handlers cannot wait for a block, and the allocator meets other sizes elsewhere: the first screen brings both. The network thread
        # starts at the first key: its fault makes the launcher unpack what a prompt needs. The gateway here has no TLS, which the first key needs too.
        function placed(group, name) {
            if (name ~ /^_(on_(wake|stop|fatal)_signal|proc_sigchld|sys_term_restore|term_cook|write_all_fd|bind_find)$/) return group == 1 ? 1 : 2
            if (name ~ /\$std\.rt\.(slab|buf|cache|str|arena)_/) return group == 1 ? 1 : 2
            if (name ~ /^_(shake|judged?|start_judge|check_chain|tls_ready|settle|sys_wire_judged|on_address|sys_net_watch_child|find_name|step|usable|waiting)$/) return 3
            return name == "_lib_thread" ? 4 : group
        }
        $2 ~ /^_OUTLINED_FUNCTION_/ { next }
        { group[++n] = placed($1, $2); name[n] = $2; same[plain($2)]++ }
        END {
            for (g = 1; g <= 4; g++) {
                for (i = 1; i <= n; i++) if (group[i] == g) {
                    # A name that several functions share stays whole, unless only a number tells them apart.
                    listed = same[plain(name[i])] > 1 && name[i] !~ /^[^$]*\.[0-9]+$/ ? name[i] : plain(name[i])
                    if (!(listed in done)) print g, listed
                    done[listed] = 1
                }
            }
        }' "$work/ran" | LC_ALL=C sort | awk 'last && last != $1 { print "" } { print $2; last = $1 }'
    exit
fi
if [ "$1" = order ]; then cat "$2"; else nm -n "$2" | awk 'NF == 3 { print $3, $1 }'; fi | awk -v mode="$1" "$names"'
    # The shared starts and ends of functions run with whatever runs first.
    function group(name) { return name ~ /^_OUTLINED_FUNCTION_/ ? 1 : name in of ? of[name] : plain(name) in of ? of[plain(name)] : groups + 1 }
    function offset(hex, i, n) {
        for (i = length(hex) - 7; i <= length(hex); i++) n = n * 16 + index("123456789abcdef", substr(hex, i, 1))
        return n
    }
    NR == FNR { if ($0 == "") groups++; else { of[$0] = groups; listed[++n] = $0 }; next }
    { found[$1] = found[plain($1)] = 1; k = group($1) }
    mode == "order" { lines[k] = lines[k] $1 "\n"; next }
    { if (last && last <= groups) end[last] = offset($2); last = k }
    END {
        for (i = 1; i <= n; i++) if (!(listed[i] in found)) {
            # The order file does not have the functions of the C files.
            if (mode == "order") lines[of[listed[i]]] = lines[of[listed[i]]] listed[i] "\n"
            else if (!hashed(listed[i]) && listed[i] !~ /\$/) { print "hot.txt: the program has no " listed[i] > "/dev/stderr"; bad = 1 }
        }
        if (bad) exit 1
        for (k = 1; k <= groups + 1; k++) printf "%s", lines[k]
        for (k = 1; mode == "pages" && k <= groups; k++) printf "%d%s", int((end[k] + 16383) / 16384), (k < groups ? "," : "\n")
    }' groups=1 "$hot" -
