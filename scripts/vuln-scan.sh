#!/bin/bash
# Offline vulnerability scan of the components in docs/sbom.cdx.json.
#
# There is no network access here and none is wanted: the scan reads the
# snapshots under standards/vuln-db/ that standards/scripts/update-vuln-db.sh
# fetched, so the same tree and the same snapshot always produce the same
# verdict.
#
# What gates: a component version that an advisory says is affected, where the
# advisory carries a CVE that is listed by CISA KEV or scored at or above the
# EPSS threshold (default 0.10). Anything else that matched is reported as a
# note and does not gate.
#
# What does not gate, and is printed anyway: components the offline data cannot
# match. The kernel is the clearest case, and the reason is recorded in the
# SBOM rather than left to be guessed. A scan that silently skipped them would
# read as a pass.
#
# Exit status
#   0  nothing gated
#   1  at least one finding gated
#   2  the scan could not run, or the SBOM no longer matches the tree
#
# Usage: scripts/vuln-scan.sh [options]
#   --db DIR            vulnerability snapshots (default standards/vuln-db)
#   --sbom FILE         bill of materials (default docs/sbom.cdx.json)
#   --epss NUMBER       gating EPSS score (default 0.10)
#   --max-age DAYS      warn when the snapshot is older than this (default 30)
#   --waivers FILE      accepted findings (default docs/vuln-waivers.txt)
#   --no-waivers        ignore them, and gate on everything
#   --inventory-only    check that the SBOM still describes the tree, then stop.
#                       Needs no vulnerability data, so CI can run it on every
#                       push; the scan itself needs a gigabyte of snapshots and
#                       runs before a release
#   --quiet             findings and the summary only
set -u -o pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
db="$root/standards/vuln-db"
sbom="$root/docs/sbom.cdx.json"
waivers="$root/docs/vuln-waivers.txt"
epss_gate=0.10
max_age=30
use_waivers=1
inventory_only=0
quiet=0

while [ $# -gt 0 ]; do
  case "$1" in
    --db) db=$2; shift 2 ;;
    --sbom) sbom=$2; shift 2 ;;
    --epss) epss_gate=$2; shift 2 ;;
    --max-age) max_age=$2; shift 2 ;;
    --waivers) waivers=$2; shift 2 ;;
    --no-waivers) use_waivers=0; shift ;;
    --inventory-only) inventory_only=1; shift ;;
    --quiet) quiet=1; shift ;;
    -h|--help) sed -n '2,38p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) printf 'vuln-scan: unknown option: %s\n' "$1" >&2; exit 2 ;;
  esac
done

say() { [ "$quiet" = 1 ] || printf '%s\n' "$*"; }
note() { printf '%s\n' "$*"; }
die() { printf 'vuln-scan: %s\n' "$*" >&2; exit 2; }

# --- Preflight. A missing prerequisite is a failure to scan, never a pass. ---

command -v jq >/dev/null 2>&1 || die "jq is required"
[ -r "$sbom" ] || die "no bill of materials at ${sbom#"$root"/}"
jq -e '.bomFormat == "CycloneDX"' "$sbom" >/dev/null 2>&1 ||
  die "${sbom#"$root"/} is not a CycloneDX document"

# --- The SBOM has to still describe this tree. -------------------------------
#
# An inventory that drifts is the failure mode of every SBOM, and it fails
# quietly: the scan keeps passing because it is scanning a shorter list than
# the one that ships. Both checks below therefore exit 2, not 0.

project_version=$(sed -n 's/^[[:space:]]*VERSION[[:space:]]\+\([0-9][^[:space:])]*\).*/\1/p' \
  "$root/CMakeLists.txt" | head -1)
sbom_version=$(jq -r '.metadata.component.version' "$sbom")
if [ -n "$project_version" ] && [ "$project_version" != "$sbom_version" ]; then
  die "the bill of materials says seqc $sbom_version, CMakeLists.txt says $project_version.
    Regenerate the inventory for the version being released."
fi

lock="$root/website/package-lock.json"
if [ -r "$lock" ]; then
  drift=$(
    {
      jq -r '.packages | to_entries[]
             | select(.key | startswith("node_modules/"))
             | select(.value.version != null)
             | "\(.key | sub("^.*node_modules/"; ""))@\(.value.version)"' "$lock" | sort -u
      jq -r '.components[] | select(.purl | startswith("pkg:npm/"))
             | "\(.name)@\(.version)"' "$sbom" | sort -u
    } | sort | uniq -u
  )
  if [ -n "$drift" ]; then
    note "the bill of materials no longer matches website/package-lock.json:"
    # shellcheck disable=SC2086  # one line per entry is the point
    printf '  %s\n' $drift
    die "regenerate the npm section of ${sbom#"$root"/}"
  fi
fi

if [ "$inventory_only" = 1 ]; then
  printf 'vuln-scan: the inventory still describes this tree (%s component(s))\n' \
    "$(jq -r '.components | length' "$sbom")"
  exit 0
fi

[ -d "$db" ] || die "no vulnerability data at ${db#"$root"/}
    Fetch it with standards/scripts/update-vuln-db.sh. The data is deliberately
    not in the repository: it is large, it is regenerable, and a stale copy
    committed next to the code would be worse than no copy."

kev_csv="$db/kev/known_exploited_vulnerabilities.csv"
epss_csv="$db/epss/epss_scores-current.csv"
osv_npm="$db/osv/npm"
osv_git="$db/osv/GIT"
for required in "$kev_csv" "$epss_csv"; do
  [ -r "$required" ] || die "missing ${required#"$db"/} under ${db#"$root"/}"
done
for required in "$osv_npm" "$osv_git"; do
  [ -d "$required" ] || die "missing ${required#"$db"/} under ${db#"$root"/}"
done

manifest="$db/MANIFEST.txt"
fetched=""
if [ -r "$manifest" ]; then
  fetched=$(sed -n 's/^Vulnerability data last checked: //p' "$manifest" | head -1)
fi
if [ -n "$fetched" ]; then
  then_s=$(date -u -d "$fetched" +%s 2>/dev/null || echo "")
  if [ -n "$then_s" ]; then
    age=$(( ( $(date -u +%s) - then_s ) / 86400 ))
    say "data:      $fetched (${age} day(s) old)"
    if [ "$age" -gt "$max_age" ]; then
      note "warning: the vulnerability data is ${age} days old, past --max-age ${max_age}."
      note "         Refresh it with standards/scripts/update-vuln-db.sh."
    fi
  fi
fi

work=$(mktemp -d) || die "cannot create a working directory"
trap 'rm -rf "$work"' EXIT

# --- Version comparison. -----------------------------------------------------
#
# Dotted numeric fields, left to right, missing fields read as zero. A
# prerelease suffix is dropped before comparing, so 1.2.0-rc1 compares equal to
# 1.2.0: that errs towards reporting, which is the safe direction here. Build
# numbers such as llama.cpp's b13656 are compared as tags, not versions, so
# they never reach this function.
ver_cmp() {
  local a=${1%%-*} b=${2%%-*} i x y
  local -a av bv
  IFS='.' read -r -a av <<<"$a"
  IFS='.' read -r -a bv <<<"$b"
  for ((i = 0; i < 6; i++)); do
    x=${av[i]:-0}; y=${bv[i]:-0}
    x=${x//[^0-9]/}; y=${y//[^0-9]/}
    x=$((10#${x:-0})); y=$((10#${y:-0}))
    ((x < y)) && { printf -- '-1\n'; return; }
    ((x > y)) && { printf '1\n'; return; }
  done
  printf '0\n'
}

# Is $1 inside the half-open interval [introduced, fixed) or [introduced,
# last_affected]?
in_range() {
  local version=$1 introduced=$2 fixed=$3 last=$4
  if [ -n "$introduced" ] && [ "$introduced" != "0" ]; then
    [ "$(ver_cmp "$version" "$introduced")" = "-1" ] && return 1
  fi
  if [ -n "$fixed" ]; then
    [ "$(ver_cmp "$version" "$fixed")" = "-1" ] || return 1
  fi
  if [ -n "$last" ]; then
    [ "$(ver_cmp "$version" "$last")" = "1" ] && return 1
  fi
  [ -n "$fixed" ] || [ -n "$last" ] || [ -n "$introduced" ]
}

# --- Advisory extraction. ----------------------------------------------------
#
# One row per (package, version interval): package, introduced, fixed,
# last_affected, enumerated versions, advisory id, CVE aliases. A range holds
# an ordered event list that can open and close several times, so the events
# are folded into intervals rather than reduced to their first element.
#
# Fields are joined with U+001F, not a tab. Tab is an IFS whitespace character,
# so `IFS=$'\t' read` collapses a run of tabs into one separator and silently
# shifts every field after an empty one. Most of these fields are empty most of
# the time.
read -r -d '' jq_rows <<'JQ'
def intervals:
  reduce .[] as $e ([];
    if $e.introduced then . + [{i: $e.introduced, f: "", l: ""}]
    elif ($e.fixed // "") != "" and (length > 0) then .[0:-1] + [(.[-1] + {f: $e.fixed})]
    elif ($e.last_affected // "") != "" and (length > 0) then .[0:-1] + [(.[-1] + {l: $e.last_affected})]
    else . end);
. as $a
| ([$a.id] + ($a.aliases // []) | map(select(startswith("CVE-"))) | unique | join(" ")) as $cves
| $a.affected[]?
| . as $aff
| (if $select_ecosystem == "" then ($aff.package.name // $component)
   else ($aff.package.name // "") end) as $pkg
| select($select_ecosystem == "" or ($aff.package.ecosystem // "") == $select_ecosystem)
| select($select_repo == "" or
         ([$aff.ranges[]? | select(.type == "GIT") | .repo] | index($select_repo) != null))
| ((($aff.versions // []) | join(" "))) as $enumerated
| [$aff.ranges[]? | select(.type == "SEMVER" or .type == "ECOSYSTEM") | (.events | intervals)]
| flatten
| if length == 0 then [[$pkg, "", "", "", $enumerated, $a.id, $cves]]
  else map([$pkg, (.i // ""), (.f // ""), (.l // ""), $enumerated, $a.id, $cves])
  end
| .[]
| join("\u001f")
JQ

# Pull every advisory row that could touch the named packages in an OSV
# directory. The grep is a filter, not the match: it only narrows 200k files to
# the handful that mention the name at all, and jq decides.
collect_rows() {
  local dir=$1 patterns=$2 ecosystem=$3 repo=$4 component=$5 out=$6
  : >"$out"
  local candidates="$work/candidates"
  grep -rlF -f "$patterns" "$dir" >"$candidates" 2>/dev/null
  [ -s "$candidates" ] || return 0
  # xargs in batches: the candidate list can be longer than one command line.
  xargs -a "$candidates" -r -n 200 \
    jq -r --arg select_ecosystem "$ecosystem" --arg select_repo "$repo" \
       --arg component "$component" "$jq_rows" 2>/dev/null >>"$out"
  return 0
}

# --- KEV and EPSS. -----------------------------------------------------------

declare -A kev_seen=()
while IFS= read -r cve; do kev_seen["$cve"]=1; done < <(
  cut -d, -f1 "$kev_csv" | grep '^CVE-'
)
say "kev:       ${#kev_seen[@]} exploited CVEs"

epss_of() {
  local score
  score=$(grep -m1 "^$1," "$epss_csv" | cut -d, -f2)
  printf '%s\n' "${score:-}"
}

# Compare two decimal fractions without floating point: 0.10 and 0.1 both
# become 10000 at five places.
scaled() {
  local v=${1:-0} whole frac
  whole=${v%%.*}
  frac=${v#*.}
  [ "$frac" = "$v" ] && frac=0
  frac=${frac}00000
  printf '%s\n' "$((10#${whole:-0} * 100000 + 10#${frac:0:5}))"
}
epss_gate_scaled=$(scaled "$epss_gate")

# --- Waivers. ----------------------------------------------------------------
#
# A waiver suppresses one CVE on one component until a stated date. It is kept
# separate from the threshold on purpose: lowering the gate to get past a known
# false positive would lower it for everything that comes after. --no-waivers
# shows the unsuppressed result, which is the one to review.

declare -A waiver_until=()
declare -A waiver_why=()
declare -A waiver_used=()
if [ "$use_waivers" = 1 ] && [ -r "$waivers" ]; then
  while IFS='|' read -r w_component w_cve w_expires w_evidence; do
    w_component=$(printf '%s' "$w_component" | tr -d '[:space:]')
    [ -n "$w_component" ] || continue
    case "$w_component" in '#'*) continue ;; esac
    w_cve=$(printf '%s' "$w_cve" | tr -d '[:space:]')
    w_expires=$(printf '%s' "$w_expires" | tr -d '[:space:]')
    w_evidence=${w_evidence# }
    [ -n "$w_cve" ] && [ -n "$w_expires" ] ||
      die "${waivers#"$root"/}: every waiver needs a component, a CVE, and an expiry
    offending line: $w_component"
    date -u -d "$w_expires" +%s >/dev/null 2>&1 ||
      die "${waivers#"$root"/}: $w_component $w_cve has an unreadable expiry: $w_expires"
    waiver_until["$w_component $w_cve"]=$w_expires
    waiver_why["$w_component $w_cve"]=$w_evidence
  done <"$waivers"
  say "waivers:   ${#waiver_until[@]} accepted finding(s) from ${waivers#"$root"/}"
fi

today=$(date -u +%Y-%m-%d)

# --- Walk the components. ----------------------------------------------------

gated=0
noted=0
waived=0
uncovered=0
matched_components=0
scanned_components=0
report="$work/report"
: >"$report"

record() {
  local verdict=$1 component=$2 version=$3 advisory=$4 cve=$5 score=$6 why=$7
  printf '%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s\n' \
    "$verdict" "$component" "$version" "$advisory" "$cve" "$score" "$why" >>"$report"
}

# Classify one advisory row that matched, by its worst CVE.
classify() {
  local component=$1 version=$2 advisory=$3 cves=$4
  local cve score score_scaled worst="note" worst_cve="" worst_score="" worst_why=""
  if [ -z "$cves" ]; then
    record note "$component" "$version" "$advisory" "-" "-" "no CVE assigned"
    noted=$((noted + 1))
    return
  fi
  for cve in $cves; do
    score=$(epss_of "$cve")
    score_scaled=$(scaled "$score")
    if [ -n "${kev_seen[$cve]:-}" ]; then
      worst="gate"; worst_cve=$cve; worst_score=${score:-n/a}
      worst_why="listed by CISA KEV"
      break
    fi
    if [ -n "$score" ] && [ "$score_scaled" -ge "$epss_gate_scaled" ]; then
      if [ "$worst" != "gate" ]; then
        worst="gate"; worst_cve=$cve; worst_score=$score
        worst_why="EPSS $score at or above $epss_gate"
      fi
    elif [ -z "$worst_cve" ]; then
      worst_cve=$cve; worst_score=${score:-n/a}
      worst_why="EPSS ${score:-unscored} below $epss_gate"
    fi
  done
  if [ "$worst" = "gate" ]; then
    local key="$component $worst_cve"
    local expires=${waiver_until[$key]:-}
    if [ -n "$expires" ]; then
      waiver_used["$key"]=1
      if [[ "$expires" > "$today" ]]; then
        record waived "$component" "$version" "$advisory" "$worst_cve" \
          "$worst_score" "waived until $expires: ${waiver_why[$key]}"
        waived=$((waived + 1))
        return
      fi
      worst_why="$worst_why; the waiver expired on $expires"
    fi
  fi
  record "$worst" "$component" "$version" "$advisory" "$worst_cve" "$worst_score" "$worst_why"
  if [ "$worst" = "gate" ]; then gated=$((gated + 1)); else noted=$((noted + 1)); fi
}

# npm: one grep for the whole tree, then one match pass per package.
npm_names="$work/npm-names"
jq -r '.components[] | select(.purl | startswith("pkg:npm/")) | "\"name\":\"\(.name)\""' \
  "$sbom" | sort -u >"$npm_names"
npm_rows="$work/npm-rows"
if [ -s "$npm_names" ]; then
  say "npm:       $(wc -l <"$npm_names") package(s) from website/package-lock.json"
  collect_rows "$osv_npm" "$npm_names" npm "" "" "$npm_rows"
else
  : >"$npm_rows"
fi

while IFS=$'\x1f' read -r ref name version strategy repo prefix reason; do
  scanned_components=$((scanned_components + 1))
  hit=0
  case "$strategy" in
    osv-npm)
      while IFS=$'\x1f' read -r pkg introduced fixed last enumerated advisory cves; do
        [ "$pkg" = "$name" ] || continue
        if in_range "$version" "$introduced" "$fixed" "$last" ||
           [[ " $enumerated " == *" $version "* ]]; then
          classify "$name" "$version" "$advisory" "$cves"
          hit=1
        fi
      done <"$npm_rows"
      ;;
    osv-git-semver|osv-git-tags)
      rows="$work/rows.$ref"
      printf '%s\n' "$repo" >"$work/pattern.$ref"
      collect_rows "$osv_git" "$work/pattern.$ref" "" "$repo" "$name" "$rows"
      while IFS=$'\x1f' read -r pkg introduced fixed last enumerated advisory cves; do
        if [ "$strategy" = "osv-git-semver" ]; then
          in_range "$version" "$introduced" "$fixed" "$last" || continue
        else
          [[ " $enumerated " == *" ${prefix}${version} "* ]] || continue
        fi
        classify "$name" "$version" "$advisory" "$cves"
        hit=1
      done <"$rows"
      ;;
    none)
      record uncovered "$name" "$version" "-" "-" "-" "$reason"
      uncovered=$((uncovered + 1))
      continue
      ;;
    *)
      die "component $ref declares an unknown scan strategy: $strategy"
      ;;
  esac
  [ "$hit" = 0 ] || matched_components=$((matched_components + 1))
done < <(
  jq -r '
    def p($k): (.properties // [] | map(select(.name == $k)) | .[0].value // "");
    .components[]
    | select(p("seqc:scan:strategy") != "")
    | select(.version != "unpinned")
    | [."bom-ref", .name, .version, p("seqc:scan:strategy"),
       p("seqc:scan:repo"), p("seqc:scan:tagPrefix"), p("seqc:scan:reason")]
    | join("\u001f")' "$sbom"
)

# A component whose version the operator supplies, such as llama-server, has
# nothing to match against. Saying so is the whole point.
while IFS=$'\x1f' read -r name reason; do
  record uncovered "$name" "unpinned" "-" "-" "-" \
    "${reason:-no version is pinned by seqc; scan the build you installed}"
  uncovered=$((uncovered + 1))
done < <(
  jq -r '.components[] | select(.version == "unpinned")
         | [.name, ((.properties // [] | map(select(.name == "seqc:scan:reason"))
                     | .[0].value // ""))] | join("\u001f")' "$sbom"
)

# --- Report. -----------------------------------------------------------------

print_section() {
  local verdict=$1 heading=$2
  awk -F'\037' -v want="$verdict" 'BEGIN { n = 0 }
    $1 == want {
      if (n == 0) { printf "\n" }
      n++
      printf "  %-28s %-12s %-22s %-18s %s\n", $2, $3, $4, $5, $7
    }
    END { exit (n == 0) }' "$report" >"$work/section" && {
      printf '\n%s\n' "$heading"
      cat "$work/section"
    }
}

say ""
say "components: $scanned_components scanned by version, $matched_components with \
a match, $uncovered not matchable offline"

print_section gate "gating findings (KEV, or EPSS at or above $epss_gate):"
print_section waived "waived, and would otherwise gate:"
print_section note "matched but not gating:"
[ "$quiet" = 1 ] || print_section uncovered "not matchable from the offline data:"

# A waiver nothing matched has outlived whatever it was written for.
stale=""
for key in "${!waiver_until[@]}"; do
  [ -n "${waiver_used[$key]:-}" ] || stale="$stale$key"$'\n'
done
if [ -n "$stale" ]; then
  printf '\nwaivers that matched nothing, and should be deleted:\n'
  printf '%s' "$stale" | sed 's/^/  /'
fi

printf '\nvuln-scan: %d gating, %d waived, %d reported, %d component(s) not covered\n' \
  "$gated" "$waived" "$noted" "$uncovered"

if [ "$gated" -gt 0 ]; then
  printf 'vuln-scan: fail\n'
  exit 1
fi
printf 'vuln-scan: ok\n'
exit 0
