#!/bin/sh
# End-to-end eSCL scan through escl-usb-bridge, as a LAN client would do it.
# usage: scan-e2e.sh <base-url> <Platen|Feeder> <RGB24|Grayscale8> <dpi> <image/jpeg|application/pdf> <outdir> [abort_after_s]
# With abort_after_s the first NextDocument download is cut off after that many
# seconds to check that the bridge cancels the job and the scanner is freed.
set -u
B=$1 SRC=$2 COLOR=$3 RES=$4 FMT=$5 OUT=$6 ABORT=${7:-}
mkdir -p "$OUT"
ext=jpg; [ "$FMT" = application/pdf ] && ext=pdf

status() { curl -s -m 30 "$B/eSCL/ScannerStatus" | grep -o '<pwg:State>[^<]*\|<scan:AdfState>[^<]*' | sed 's/<[^>]*>//' | tr '\n' ' '; echo; }

settings="<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<scan:ScanSettings xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\">
<pwg:Version>2.0</pwg:Version>
<pwg:ScanRegions><pwg:ScanRegion><pwg:Height>3508</pwg:Height><pwg:ContentRegionUnits>escl:ThreeHundredthsOfInches</pwg:ContentRegionUnits><pwg:Width>2480</pwg:Width><pwg:XOffset>0</pwg:XOffset><pwg:YOffset>0</pwg:YOffset></pwg:ScanRegion></pwg:ScanRegions>
<pwg:DocumentFormat>$FMT</pwg:DocumentFormat>
<pwg:InputSource>$SRC</pwg:InputSource>
<scan:ColorMode>$COLOR</scan:ColorMode>
<scan:XResolution>$RES</scan:XResolution><scan:YResolution>$RES</scan:YResolution>
</scan:ScanSettings>"

echo "before: $(status)"
t0=$(date +%s)
loc=$(curl -s -m 30 -D - -o /dev/null -H 'Content-Type: text/xml' --data-binary "$settings" "$B/eSCL/ScanJobs" |
      tr -d '\r' | awk 'NR==1{print > "/dev/stderr"} tolower($1)=="location:"{print $2}')
[ -n "$loc" ] || { echo "no job created"; exit 1; }
job=${loc#http://*/}; job=/${job#/}
echo "job: $job"

page=0
while :; do
    if [ -n "$ABORT" ]; then
        # read slowly so the download is still running when curl gives up
        code=$(curl -s -m "$ABORT" --limit-rate 20k -o "$OUT/aborted.$ext" -w '%{http_code}' "$B$job/NextDocument")
        rc=$?
        [ "$code" = 503 ] && { sleep 1; continue; }
        if [ $rc -eq 28 ]; then
            echo "NextDocument cut off after ${ABORT}s mid-transfer (HTTP $code, $(wc -c < "$OUT/aborted.$ext") bytes received)"
        else
            echo "NextDocument finished before the cut-off (curl rc=$rc, HTTP $code) - test inconclusive"
        fi
        break
    fi
    code=$(curl -s -m 180 -o "$OUT/page.tmp" -w '%{http_code}' "$B$job/NextDocument")
    case $code in
    200) page=$((page + 1)); mv "$OUT/page.tmp" "$OUT/page$page.$ext"
         echo "page $page: $(wc -c < "$OUT/page$page.$ext") bytes at +$(( $(date +%s) - t0 ))s" ;;
    503) sleep 1 ;;
    404) echo "no more pages (+$(( $(date +%s) - t0 ))s)"; break ;;
    *)   echo "unexpected HTTP $code"; break ;;
    esac
done
rm -f "$OUT/page.tmp"
sleep 2
echo "after:  $(status)"
