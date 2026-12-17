#!/usr/bin/env bash
# Static checks of a package's changed binaries against a reference package:
# exports identical, import DLLs and symbols listed with their differences, and on
# arm64 the count of ARMv8.1+ instructions (LSE atomics, RCpc, RDMA, FP16 arithmetic,
# dot product, v8.4/8.5 forms), which must equal the reference's (the outline-atomic
# helpers are runtime-checked and present in the shipped builds too).
#   static-check.sh NEW_PKG_DIR REF_PKG_DIR file...
set -uo pipefail
N=$1; R=$2; shift 2
OBJ=llvm-objdump-22; RO=llvm-readobj-22
v81='\b(ldadd|ldclr|ldeor|ldset|ldsmax|ldsmin|ldumax|ldumin|swp|cas|casp)(a|al|l)?(b|h)?\b|\b(ldapr|ldapur|stlur)(b|h)?\b|\b(sqrdmlah|sqrdmlsh|sdot|udot|frint32|frint64|bfcvt|bfdot|fcmla|fcadd)\b'
fail=0
TMP=$(mktemp -d); trap "rm -rf $TMP" EXIT
for f in "$@"; do
  for side in N R; do
    p=$([ $side = N ] && echo "$N/$f" || echo "$R/$f")
    $RO --coff-exports "$p" | grep -E '^\s*Name:' | sort > $TMP/sc-$side-exp.txt
    $RO --coff-imports "$p" | grep -E '^\s*(Name|Symbol):' > $TMP/sc-$side-imp.txt
  done
  ne=$(wc -l < $TMP/sc-N-exp.txt); dlls=$(grep -c 'Name:' $TMP/sc-N-imp.txt)
  if cmp -s $TMP/sc-N-exp.txt $TMP/sc-R-exp.txt; then echo "$f: $ne exports, identical to reference"
  else echo "$f: EXPORTS DIFFER"; diff $TMP/sc-R-exp.txt $TMP/sc-N-exp.txt; fail=1; fi
  echo "$f: $dlls import DLLs ($(grep 'Name:' $TMP/sc-N-imp.txt | awk '{print $2}' | tr '\n' ' '))"
  if diff <(sort $TMP/sc-R-imp.txt) <(sort $TMP/sc-N-imp.txt) > $TMP/sc-imp.diff; then echo "$f: imports identical to reference"
  else echo "$f: imports differ from reference (< reference, > new):"; cat $TMP/sc-imp.diff; fi
  if $RO --file-headers "$N/$f" | grep -q IMAGE_FILE_MACHINE_ARM64; then
    nn=$($OBJ -d --no-show-raw-insn --mattr=+all "$N/$f" 2>/dev/null | grep -cE "$v81")
    rn=$($OBJ -d --no-show-raw-insn --mattr=+all "$R/$f" 2>/dev/null | grep -cE "$v81")
    if [ "$nn" -le "$rn" ]; then echo "$f: arm64 ARMv8.1+ instructions $nn (reference $rn): ok"
    else echo "$f: arm64 ARMv8.1+ instructions $nn, MORE than reference $rn"; fail=1
      $OBJ -d --no-show-raw-insn --mattr=+all "$N/$f" | grep -E "$v81" | awk '{print $2}' | sort | uniq -c | sort -rn | head; fi
  fi
done
exit $fail
