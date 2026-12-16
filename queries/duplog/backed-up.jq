# qclone dup log: source files whose exact contents are also on a backup.
# Usage: jq -n -r --arg src SOURCE -f backed-up.jq DUPLOG
#
# DUPLOG comes from one scan given the source folder and the backup folder:
#   qclone --scan --files-only --duplog DUPLOG SOURCE BACKUP
# SOURCE is the source folder exactly as the dup log's header names it (its
# absolute path). Every other folder in that scan counts as the backup.
#
# Contents are matched, never names or paths: a file renamed or moved on the
# backup still matches. Each source path is listed with the backup paths that
# hold the same bytes. A source file not listed has no copy on the backup.
# Empty files are left out (all empty files match each other). A partial dup
# log (a stopped scan) is refused: it covers only the files read before the
# stop, so it can't say what's missing.
def raw: if type == "string" then . else (.b64 | @base64d) end;
def shown: if type == "string" then tojson else "base64:" + .b64 end;
def under($root): raw as $p
  | ($root | raw) as $r
  | ($r | if endswith("/") then . else . + "/" end) as $d
  | $p == $r or ($p | startswith($d));
(try input catch null) as $h
| if ($h | type) != "object" or $h.t != "header"
  then error("not a qclone dup log, or an empty one (a scan that was killed)") else . end
| if $h.complete == false
  then error("a partial dup log (the scan was stopped): rerun the scan to the end") else . end
| ($h.roots | map(select(raw == $src))) as $srcs
| if ($srcs | length) != 1
  then error("--arg src must be one of the dup log's folders: "
             + ($h.roots | map(shown) | join(", "))) else . end
| ($srcs[0]) as $s
| ($h.roots | map(select(raw != $src))) as $backups
| if ($backups | length) == 0
  then error("the scan had only the source folder: give it the backup folder too") else . end
| [inputs
   | select(.t == "content" and .size > 0)
   | [.paths[].path] as $all
   | ($all | map(select(under($s)))) as $in
   | ($all | map(select(. as $p | any($backups[]; . as $b | $p | under($b))))) as $out
   | select(($in | length) > 0 and ($out | length) > 0)
   | {size, in: $in, out: $out}]
| (.[] | .out as $out | .in[] | shown, ($out[] | "  = " + shown)),
  "",
  "\([.[].in[]] | length) source files (\([.[] | .size * (.in | length)] | add // 0) bytes) have their exact contents on the backup.",
  "A source file not listed above has no copy there."
