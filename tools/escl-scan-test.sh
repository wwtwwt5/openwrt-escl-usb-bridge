#!/bin/sh
# One-shot eSCL scan test over HP USB IPP interface 5 (status via interface 6).
# usage: sh escl-scan-test.sh [settings.xml]
# Creates a scan job, fetches every page without pausing (503 -> retry each
# second), stores page bodies as /tmp/scan-pageN.jpg, then shows final status.
P=/tmp/usbhttp-probe
S=${1:-/tmp/scan-adf-duplex.xml}
cd /tmp || exit 1
rm -f post.out page.out page.err page*.hdr scan-page*.jpg job.txt

status() {
    $P 6 0c 8c /eSCL/ScannerStatus 2>/dev/null | sed 's/<scan:JobInfo>/\n<scan:JobInfo>/g' |
        grep -o '<pwg:State>[^<]*\|<scan:AdfState>[^<]*\|<pwg:JobUri>[^<]*\|<pwg:ImagesCompleted>[^<]*\|<pwg:JobState>[^<]*\|<pwg:JobStateReason>[^<]*' |
        head -"$1"
}

echo "== before =="; date +%T; status 2
if grep -q Feeder "$S"; then
    $P 6 0c 8c /eSCL/ScannerStatus 2>/dev/null | grep -q ScannerAdfLoaded || { echo "ADF is not loaded, abort"; exit 1; }
fi

echo "== POST ScanJobs =="
$P 5 0b 8b /eSCL/ScanJobs 15000 POST "$S" > post.out 2> /dev/null || { echo "POST failed"; exit 1; }
head -1 post.out | tr -d '\r'
grep -i '^Location:' post.out | sed -E 's#^[Ll]ocation: *(https?://[^/]*)?##; s#\r$##' > job.txt
read J < job.txt
[ -n "$J" ] || { echo "no job location"; exit 1; }
echo "job=$J"

p=x
t=""
while [ ${#p} -le 20 ] && [ ${#t} -lt 120 ]; do
    $P 5 0b 8b "$J/NextDocument" 60000 GET - "scan-page${#p}.jpg" > page.out 2> page.err
    if grep -q '^HTTP/1.1 200' page.out; then
        mv page.out "page${#p}.hdr"
        printf 'page %s: HTTP 200 at ' "${#p}"; date +%T
        p="${p}x"
        t=""
    elif grep -q '^HTTP/1.1 404' page.out; then
        printf 'HTTP 404 (no more pages) at '; date +%T
        break
    elif grep -q '^HTTP/1.1 503' page.out; then
        t="${t}x"
        sleep 1
    else
        echo "unexpected reply:"; head -1 page.out | tr -d '\r'; tail -2 page.err
        break
    fi
done
[ ${#t} -ge 120 ] && echo "gave up waiting for the next page"
rm -f scan-page${#p}.jpg

echo "== pages =="
for f in scan-page*.jpg; do
    [ -f "$f" ] || continue
    printf '%s: ' "$f"; wc -c < "$f"
    head -c 4 "$f" | od -An -tx1
done
grep -ih '^Content-Type\|^Transfer-Encoding' page*.hdr 2> /dev/null | tr -d '\r' | sort | uniq -c

echo "== after =="; date +%T; status 6
ls -l /dev/usb/lp0
