#!/bin/bash
# gen_corpus.sh — generate a realistic multi-type file corpus for recovery testing.
#
# Output: <dir>/<files...> + <dir>/corpus.manifest
# Manifest line: name|category|ext|size|sha256|kind|marker_or_fp
#   kind=text  -> marker_or_fp is a unique ASCII string embedded in the file
#   kind=binary-> marker_or_fp is a 16-byte mid-file fingerprint (hex) for grep
set -u
DIR="${1:-/tmp/corpus}"
mkdir -p "$DIR"
RID="${RID:-$$-$(date +%s)}"
MAN="$DIR/corpus.manifest"; : > "$MAN"

# record <name> <category> <ext> <kind>  (only if the file was created)
record() {
	local name="$1" cat="$2" ext="$3" kind="$4" path="$DIR/$1"
	[ -f "$path" ] || { echo "  skip $name (not created)" >&2; return 0; }
	local size=$(stat -c %s "$path")
	local sha=$(sha256sum "$path" | awk '{print $1}')
	local fp
	if [ "$kind" = text ]; then
		fp="MARK_${ext}_${RID}_$(echo -n "$name" | md5sum | cut -c1-8)"
	else
		local off=$(( size / 2 )); [ "$off" -gt 16 ] && off=$(( off - 16 )) || off=0
		fp=$(dd if="$path" bs=1 skip="$off" count=16 2>/dev/null | xxd -p | tr -d '\n')
	fi
	echo "$name|$cat|$ext|$size|$sha|$kind|$fp" >> "$MAN"
}
# write_text <name> <cat> <ext> <content>
write_text() {
	local name="$1" cat="$2" ext="$3"; shift 3
	local fp="MARK_${ext}_${RID}_$(echo -n "$name" | md5sum | cut -c1-8)"
	{ printf '%s\n' "# $name"; printf '%s\n' "$@"; printf '\n# %s\n# end\n' "$fp"; } > "$DIR/$name"
	record "$name" "$cat" "$ext" text
}

# ── code ──
write_text hello.py code py 'def main():' '    print("hello xfs")' 'if __name__=="__main__": main()'
write_text parser.c code c '#include <stdio.h>' 'int main(int c,char**v){puts(v[1]);return 0;}'
write_text app.js code js 'const http=require("http");' 'http.createServer((q,s)=>s.end("hi")).listen(8080);'
write_text main.go code go 'package main' 'func main(){println("go")}'
write_text lib.rs code rs 'pub fn add(a:i32,b:i32)->i32{a+b}'
write_text App.java code java 'class App{public static void main(String[]a){System.out.println("java");}}'
write_text deploy.sh code sh '#!/bin/bash' 'set -e' 'echo deploy'
write_text config.json code json '{"server":{"port":8080,"host":"0.0.0.0"},"log":"info"}'
write_text data.xml code xml '<root><item id="1">x</item><item id="2">y</item></root>'
write_text app.yaml code yaml 'server:\n  port: 8080\n  host: 0.0.0.0'
write_text conf.toml code toml '[server]\nport = 8080\nhost = "0.0.0.0"'
write_text opts.ini code ini '[main]\nverbose=1\ntimeout=30'

# ── config ──
write_text nginx.conf config conf 'worker_processes auto;' 'events { worker_connections 1024; }'
write_text app.cfg config cfg 'debug=true' 'max_conn=100'
write_text secrets.env config env 'DB_HOST=localhost' 'DB_PASS=s3cret'
write_text app.properties config properties 'app.name=demo' 'app.version=1.0'

# ── document ──
write_text readme.txt doc txt 'XFS recovery test corpus.' 'This is a plain text readme.'
write_text page.html doc html '<html><body><h1>Test</h1><p>hello</p></body></html>'
write_text data.csv doc csv 'id,name,val' '1,foo,100' '2,bar,200' '3,baz,300'
# minimal valid PDF
{ printf '%%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj\n3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 200 200]>>endobj\nxref\n0 4\n0000000000 65535 f \n%%EOF\n'; } > "$DIR/report.pdf"
record report.pdf doc pdf binary

# ── images (convert) ──
convert -size 320x240 gradient:red-blue "$DIR/img.png" 2>/dev/null; record img.png image png binary
convert -size 320x240 gradient:green-yellow "$DIR/img.jpg" 2>/dev/null; record img.jpg image jpg binary
convert -size 200x100 xc:magenta "$DIR/img.gif" 2>/dev/null; record img.gif image gif binary
convert -size 200x100 xc:teal "$DIR/img.bmp" 2>/dev/null; record img.bmp image bmp binary
convert -size 200x100 xc:orange "$DIR/img.tiff" 2>/dev/null; record img.tiff image tiff binary
convert -size 200x100 xc:purple "$DIR/img.webp" 2>/dev/null; record img.webp image webp binary
cat > "$DIR/logo.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><rect width="100" height="100" fill="blue"/><text x="10" y="50" fill="white">XFS</text></svg>
SVG
record logo.svg image svg text

# ── video (ffmpeg) ──
ffmpeg -f lavfi -i testsrc=duration=3:size=320x240:rate=15 -y -loglevel error "$DIR/clip.mp4" 2>/dev/null; record clip.mp4 video mp4 binary
ffmpeg -f lavfi -i testsrc=duration=3:size=320x240:rate=15 -y -loglevel error "$DIR/clip.webm" 2>/dev/null; record clip.webm video webm binary
ffmpeg -f lavfi -i testsrc=duration=3:size=320x240:rate=15 -y -loglevel error "$DIR/clip.mkv" 2>/dev/null; record clip.mkv video mkv binary

# ── compressed (pack the code+config text files) ──
( cd "$DIR" && zip -q corpus.zip hello.py parser.c app.js main.go lib.rs App.java deploy.sh config.json nginx.conf 2>/dev/null ); record corpus.zip compress zip binary
( cd "$DIR" && tar -czf corpus.tar.gz hello.py parser.c app.js main.go 2>/dev/null ); record corpus.tar.gz compress tgz binary
( cd "$DIR" && 7z a -bd -q corpus.7z hello.py parser.c app.js main.go lib.rs >/dev/null 2>&1 ); record corpus.7z compress 7z binary
gzip -k -c "$DIR/readme.txt" > "$DIR/readme.txt.gz"; record readme.txt.gz compress gz binary
xz -k -c "$DIR/data.csv" > "$DIR/data.csv.xz"; record data.csv.xz compress xz binary
bzip2 -k -c "$DIR/page.html" > "$DIR/page.html.bz2"; record page.html.bz2 compress bz2 binary

# ── database ──
sqlite3 "$DIR/test.db" "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, val REAL); INSERT INTO t VALUES (1,'foo',1.5),(2,'bar',2.5),(3,'baz',3.5);" 2>/dev/null; record test.db database sqlite binary
# InnoDB .ibd via a temp mariadb tablespace copy
IBD=$(sudo find /var/lib/mysql -name '*.ibd' 2>/dev/null | head -1)
if [ -n "$IBD" ]; then sudo cp "$IBD" "$DIR/sample.ibd"; record sample.ibd database innodb binary; fi
# Lucene .cfs (CODEC_MAGIC + payload) and PG heap page (crafted)
python3 -c "
import struct
open('$DIR/seg.cfs','wb').write(struct.pack('>I',0x3fd76c17)+b'LUCENE_SEG'+b'\x00'*4083)
open('$DIR/pgheap','wb').write(b'\x00'*14+struct.pack('<H',304)+struct.pack('<H',8192)+struct.pack('<H',0x2004)+b'\x00'*(4096-20))
"
record seg.cfs database lucene binary
record pgheap database pgheap binary

echo "corpus: $(wc -l < "$MAN") files in $DIR"
