# qclone dup log: the footer's whole-file columns, in tables.jq's form and order.
# Usage: jq -c -f footer-tables.jq DUPLOG
select(.t == "footer")
| .tables
| {ext: .ext, size: .size}
| map_values(map({row, files, bytes, wasted_files}) | sort_by([-.wasted_files, -.files, .row]))
