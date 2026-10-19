# qclone dup log: rebuild the whole-file columns of the two summary tables.
# Usage: jq -n -c -f tables.jq DUPLOG
def bucket:
  if . == 0 then "0"
  elif . < 4096 then "1B-4KiB"
  elif . < 65536 then "4KiB-64KiB"
  elif . < 1048576 then "64KiB-1MiB"
  elif . < 16777216 then "1MiB-16MiB"
  elif . < 268435456 then "16MiB-256MiB"
  elif . < 4294967296 then "256MiB-4GiB"
  else "4GiB+" end;
def rows: to_entries | map({row: .key} + .value) | sort_by([-.wasted_files, -.files, .row]);
reduce (inputs | select(.t == "content")) as $e ({ext: {}, size: {}};
  ($e.size | bucket) as $b
  | reduce $e.paths[] as $p (.;
      .ext[$p.ext].files += 1
      | .ext[$p.ext].bytes += $e.size
      | .ext[$p.ext].wasted_files += $p.wasted
      | .size[$b].files += 1
      | .size[$b].bytes += $e.size
      | .size[$b].wasted_files += $p.wasted))
| {ext: (.ext | rows), size: (.size | rows)}
