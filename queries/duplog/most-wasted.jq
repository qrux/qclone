# qclone dup log: duplicated contents, most wasted space first.
# Usage: jq -n -r -f most-wasted.jq DUPLOG
def shown: if (.path | type) == "string" then (.path | tojson) else "base64:" + .path.b64 end;
def key: .paths[0].path | if type == "string" then . else .b64 end;
def show:
  "\(.copies) copies, \(.inodes) distinct files, \(.size) bytes each, \(.wasted) bytes wasted",
  (.paths[] | "  " + shown
     + (if .link then "  [hard link]" else "" end)
     + (if has("shared") then
          (if .shared == null then "  [clone? unknown]"
           elif .shared > 0 then "  [clone: \(.shared) bytes shared]"
           else "" end)
        else "" end));
(try input catch null) as $h
| if ($h | type) != "object" or $h.t != "header"
  then error("not a qclone dup log, or an empty one (a scan that was killed)") else . end
| (if $h.complete == false then $h.note else empty end),
  ([inputs | select(.t == "content" and .copies > 1)]
   | sort_by([-.wasted, -.copies, key])
   | .[] | show)
