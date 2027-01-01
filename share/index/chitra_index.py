#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.12"
# dependencies = [
#   "numpy==2.5.5",
#   "onnxruntime==1.32.0",
#   "opencv-python-headless==5.1.0.95",
#   "pillow==13.0.0",
#   "rapidocr==3.10.1",
#   "sentencepiece==0.2.3",
# ]
# [tool.uv]
# exclude-newer = "2026-12-23T00:00:00Z"
# ///
"""Chitra's local image index (#435, #445, #446): what finds photos by description, by likeness, by the
text in them or by who is in them. This makes it; the app searches it (src/indexreader.cpp).

    uv run --script chitra_index.py build  [--json-progress] [--limit N] [--batch B] [--cpu] [--photo ID]...
    uv run --script chitra_index.py status [--json]
    uv run --script chitra_index.py embed  (--text TEXT | --serve) [--json]
    uv run --script chitra_index.py text   ID... [--json]
    uv run --script chitra_index.py larger (medium | thumb) [--json]
    uv run --script chitra_index.py reader (status [--json] | get [--json-progress])
    uv run --script chitra_index.py check  (--text TEXT ID... | --serve) [--json]

Nothing runs this unless the user asks. `build` embeds the thumbnails Chitra has already
cached, reads the text in photos likely to hold some, finds the faces in all of them, then reads
the text in the rest, into <data>/index.db, a disposable file beside the catalog, which is only ever read.
The command line, JSON and exit codes are a contract: docs/architecture.md, "Image index".

Imports outside the standard library stay inside the functions that need them, so `status`
is quick and the tests run without the model or its runtime.
"""
from __future__ import annotations

import argparse
from array import array
from base64 import b64encode, b85decode
from collections import Counter, deque, namedtuple
from collections.abc import Callable, Iterable, Iterator, Set
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager, redirect_stdout, suppress
import ctypes
from dataclasses import dataclass
import errno
import fcntl
import hashlib
import http.client
from functools import partial
from itertools import batched, chain, islice
import json
import math
import os
from pathlib import Path
import select
import shutil
import signal
import sqlite3
import struct
import subprocess
import sys
import threading
import time
import urllib.request

# onnxruntime reports its use to Microsoft, with an id it keeps in ~/.cache. Its disable_telemetry_events() doesn't
# stop the connection; this does, set before the first import of it.
os.environ["ORT_DISABLE_TELEMETRY"] = "1"
# numpy's OpenBLAS otherwise splits every small product of the face naming over all cores, where its threads mostly
# wait for each other: 30 times the CPU, and slower too (#821). It reads this once, when numpy is first imported.
os.environ["OPENBLAS_NUM_THREADS"] = "1"

FORMAT_VERSION = 1  # the app reads the index too: src/indexreader.cpp has this and the names of the models below
SOURCE = "icloud"
VIDEO, SCREENSHOT = 1 << 0, 1 << 7  # their bits in assets.media_kinds
# Originals to read text and faces from. Not HEIC, which Pillow can't open, nor RAW: of a DNG it opens a tiny preview.
READABLE_ORIGINALS = (".jpg", ".jpeg", ".png", ".webp", ".tif", ".tiff", ".gif", ".bmp")

# The script's own dependencies are the CPU runtime (380 MB installed). With a usable NVIDIA
# GPU, `build` restarts itself on this set instead (2.4 GB, mostly CUDA libraries), so nobody
# else downloads it. Keep the shared pins equal to the ones above (tests/test_index.py checks).
GPU_DEPENDENCIES = ["numpy==2.5.5", "onnxruntime-gpu[cuda,cudnn]==1.32.0", "opencv-python-headless==5.1.0.95",
                    "pillow==13.0.0", "rapidocr==3.10.1", "sentencepiece==0.2.3"]
# What the reader (#994) runs on, always on the GPU. A set of its own: with these in the one above, a computer that has
# that one would be told of a 2.4 GB download again. uv shares what both have.
READER_DEPENDENCIES = ["numpy==2.5.5", "onnxruntime-gpu[cuda,cudnn]==1.32.0", "pillow==13.0.0", "onnx==1.24.0",
                       "tokenizers==0.22.2"]
EXCLUDE_NEWER = "2026-12-23T00:00:00Z"
MIN_CUDA_VERSION = 13000  # what onnxruntime-gpu 1.32 is built for: driver 580 or newer
# The oldest GPUs it has code for, GTX 16 and RTX 20: CUDA 13 dropped those before, and cmake_linux_x64_cuda_archs in
# onnxruntime's py-cuda13-packaging-pipeline.yml starts at 75.
MIN_COMPUTE_CAPABILITY = (7, 5)
GPU_ENV_MARKER = "CHITRA_INDEX_GPU_RUNTIME"
GPU_MEMORY_LIMIT = 2 << 30
READER_THREADS = 4  # few_threads(): the fastest measured, for text and for faces
BATTERY_THREADS = 2  # the same, on battery and for every model: faster than one, and less energy for each photo

SERVE_IDLE_SECONDS = 90  # `embed --serve` and `check --serve` end when nothing is asked for this long

# Exit codes start at 10 because uv itself exits with 1 or 2 when it can't start the script.
EXIT = {
    "model_missing": 10,
    "index_missing": 11,
    "index_mismatch": 12,
    "download_failed": 13,
    "locked": 14,
    "catalog_unavailable": 15,
    "ocr_missing": 17,
    "faces_missing": 18,
    "checker_missing": 19,
    "gpu_unavailable": 20,
    "gpu_busy": 21,
    "no_space": 22,
    "self_check_failed": 23,
    "usage": 64,
    "internal": 70,
    "cancelled": 130,
}


DISK_FULL = (errno.ENOSPC, errno.EDQUOT)


class IndexFailure(Exception):
    def __init__(self, code: str, message: str, **more: int):
        super().__init__(message)
        self.code = code
        self.more = more  # for the JSON


class ReadFailed(Exception):
    """One photo's text or faces couldn't be read just now; the next photo's may be."""


class Cancelled(BaseException):
    """SIGINT or SIGTERM. Raised wherever the main thread is: every write is a transaction."""


# --- the models ------------------------------------------------------------------------------

@dataclass(frozen=True)
class ModelFile:
    name: str
    size: int
    sha256: str


def size_of(path: Path) -> int | None:
    """None without the file. One look, as another process may rename or delete it at any time."""
    try:
        return path.stat().st_size
    except OSError:
        return None


class HubModel:
    """Files of one revision of a Hugging Face repository, kept in <data>/models."""

    hub = "https://huggingface.co"
    name: str
    repo: str
    revision: str
    files: tuple[ModelFile, ...]

    def path(self, models: Path, file: ModelFile) -> Path:
        return models / self.name / self.revision[:12] / Path(file.name).name

    def here(self, models: Path, file: ModelFile) -> bool:
        """Files get their final name only after their checksum matched, so size is enough here."""
        return size_of(self.path(models, file)) == file.size

    def wanted(self, models: Path) -> tuple[ModelFile, ...]:
        """The files it has use for."""
        return self.files

    def missing_bytes(self, models: Path) -> int:
        return sum(f.size for f in self.wanted(models) if not self.here(models, f))

    def downloaded(self, models: Path) -> bool:
        return self.missing_bytes(models) == 0

    def download(self, models: Path, report: Callable[[dict], None]) -> None:
        total = sum(f.size for f in self.wanted(models))
        before = 0
        for file in self.wanted(models):
            target = self.path(models, file)
            if not self.here(models, file):
                target.parent.mkdir(parents=True, exist_ok=True)
                self._fetch(file, target, lambda n: report(
                    {"event": "download", "done_bytes": before + n, "total_bytes": total}))
            before += file.size
        report({"event": "download", "done_bytes": total, "total_bytes": total})

    @staticmethod
    def partial(target: Path) -> Path:
        return target.with_name(target.name + ".part")

    def _fetch(self, file: ModelFile, target: Path, progress: Callable[[int], None]) -> None:
        """Goes on from what an earlier run left. That stays when this one breaks off or is stopped, but not on a full
        disk: it would stay full."""
        part = self.partial(target)
        try:
            right, resumed = self._receive(file, part, progress)
            if resumed and not right:  # what was left may be to blame
                part.unlink()
                right, _ = self._receive(file, part, progress)
            if not right:
                part.unlink()
                raise OSError("its checksum doesn't match")
            os.replace(part, target)
        except (OSError, ValueError, http.client.HTTPException) as error:  # URLError and timeouts are OSErrors
            if getattr(error, "errno", None) in DISK_FULL:
                part.unlink(missing_ok=True)
            raise IndexFailure("download_failed", f"Couldn't download {file.name}: {error}") from error

    def _receive(self, file: ModelFile, part: Path, progress: Callable[[int], None]) -> tuple[bool, bool]:
        """Downloads what `part` lacks. Whether its checksum is right now, and whether some of it was there before."""
        with part.open("ab+") as out:
            if out.tell() > file.size:
                out.truncate(0)
            out.seek(0)
            digest = hashlib.file_digest(out, "sha256")
            done = before = out.tell()
            if done < file.size:
                request = urllib.request.Request(f"{self.hub}/{self.repo}/resolve/{self.revision}/{file.name}",
                                                 headers={"Range": f"bytes={done}-"} if done else {})
                with urllib.request.urlopen(request, timeout=60) as response:
                    whole, length = response.status != 206, response.length
                    # Such as the page of a hotel's network. One without a length is left to the checksum, unless there is
                    # something to lose.
                    if length != file.size - (0 if whole else done) and (done or length is not None):
                        raise OSError("the server sent something else")
                    if whole and done:
                        out.truncate(0)
                        digest, done, before = hashlib.sha256(), 0, 0
                    while chunk := response.read(1 << 20):
                        out.write(chunk)
                        digest.update(chunk)
                        done += len(chunk)
                        progress(done)
                if done < file.size and length is not None:
                    raise OSError("the connection was closed early")
        return digest.hexdigest() == file.sha256, before > 0


class Siglip2(HubModel):
    """SigLIP 2 base, 384 px (Apache 2.0): Google's weights as exported by onnx-community.

    The fp16 weights match the full-precision model; the int8 vision tower does not (it
    loses expected photos from the top results), so don't swap it in to save space."""

    # Its scores are what the app's floor for descriptions was measured on (#596): with another model,
    # measure again (kMinDescriptionScore in src/searchcontroller.cpp, and kSameMoment in src/indexreader.cpp,
    # which goes by its vectors too), name it in src/indexreader.cpp, and add this one to RETIRED_MODELS.

    name = "siglip2-base-patch16-384"
    repo = "onnx-community/siglip2-base-patch16-384-ONNX"
    revision = "99f5d40afb5331b81eecee4bb02c360fbb9cdf8a"
    dim = 768
    side = 384  # of the square images it takes, in pixels
    vision = ModelFile("onnx/vision_model_fp16.onnx", 186623196,
                       "8ee87a1e594525050f45b5c82a56ef7bdfe328d421dc696b8d28583171954d0c")
    text = ModelFile("onnx/text_model_fp16.onnx", 564862230,
                     "70fc4406fb2972672aacfc9e32855ff676fda25c031b9c99429746d53a438cfa")
    tokenizer = ModelFile("tokenizer.model", 4241003,
                          "61a7b147390c64585d6c3543dd6fc636906c9af3865a5548f27f31aee1d4c8e2")
    files = (vision, text, tokenizer)
    # The table of token vectors in the text model, 70% of the file: where its float16 start, and its shape.
    # They belong to that checksum. (tests/test_index_model.py compares with the model as it is.)
    token_table = ("text_model.embeddings.token_embedding.weight", 166185, (256000, 768))
    text_tokens = 64
    # Photos at least this similar to one of these are likely to hold text worth reading. Chosen
    # on 151 pictures of documents, signs, labels and screenshots (all found when they hold ten
    # words or more) and 1,100 ordinary photos (13% chosen, a third of those with any text), with the 224 px
    # model and a threshold of 0.07. On a real library, 0.068 chooses the same share of photos with this one (#596).
    text_prompts = ("a screenshot", "a document", "a page of text", "a receipt", "a sign with text",
                    "a poster with text", "a whiteboard with writing", "a book page", "a menu",
                    "a product label with text", "a presentation slide", "a ticket",
                    "a photo with a lot of text", "a handwritten note")
    text_threshold = 0.068
    # Cover scores (#843): five directions among its vectors, each 768 int8 as base85: good rather than bad,
    # then a landscape, a scenic view and a landmark rather than bad, and undressed rather than good. They belong
    # to this checkpoint's text model: make them again with tools/index/cover_directions.py.
    cover_directions = (
        "?A-AK7Y6hX0u&AV01Wis0{jo`^b7Oo{QeH`0rCVP4iO&l3IO!{2K@XD3jX{C{tof{00ZOw`~m_71_%%H4Ep>9>hvZV5E2UZ@&^+D?Fa!79uW"
        "cX`1&dL<NY7_=@j@1{p|_$C-&<A`}gz;{Sy=b^a%F<82A(r=lBB*Am{4$-wEvS3KZ)DG64AS2Mq%D|KSAd5z*xT2<isy^bz*~{s!j<EC1L22"
        "lx6L=>-V|?D*pX7z%+k3=#ML5Eb$L0u2in@%{`Y0}t-v^8^GH_a5^C7y<?X_1^Fd+z$l(3Gzeu+5+(Z1tl8pAO8Ir;06)*_V@l0$`bea673%"
        "b?*kP3_x=+ZHUA6``UnE~_8Ji76Bh>P2Ko*R?8gTJ3kd!c{R9gL_viWo>-7fo2KeOr`wIUF`tb-64b}?$3l;MP1pfvHI1uvg`0MiJ2l)E;_P"
        "5~l{QDX02n_`m>k$k4^ZZBa0`>0t1Mv#={qg)G_zV^Z-U;>%AnouJ=?VS=?e^gl`u+#|{4fjx7ySMq6%+mZ{}SgR<^}Wp1_{{i{1xs34ekB`"
        "858&P{OtY#;Q9sj@f+z9_8SKU0q*Vx<^Trd{q7VF02LDV@#Xvk^6?Mx^7|D85!?dRFya#S@bL~B008p{`|SV=3hDLu;{g)|6yg!&3Ig{70TA"
        "&2A^I)~1PcG){37-a78(T(;q?3Q{Q39m_UqXM{n7RR^#K147X|YN0r~s+{QK+(?f3%u>j@16{^i>V2>ufS@%-BI0tfN+0q+qS2>bH|1N#a0{"
        "{961_XyAj%M1nl2n7ZI@&*bG`}_bB?g;n!@#hK=^6mBTFY)FP1P})H@fqg^{@?ZZ>H7#F1L_t22=Va#&Icm~{Q>sg`s)z%^8@<q;`R&S|KuJ"
        "C2<^)R_yh$U`~dj=^8fz@3JvuB{r33t1`7n}CjABb3E=(v`P2mR`~n;c9P#iT^%M{S`ve*p{r?CA;Qs^u3<CoK3I+@m{RH|)",
        "2j1oh85Hyf`TP|P{Qv^=|NZ;n@e1Mb0p<$e73BK`4EGfP@c!)n3=RMQ69)wY`YQzb`26GX0R#pN=KUn}`tb$-<@*>b6c!8o5&#eV{sjdM2Lt"
        "op;0PrJ`}Y_T^7Hr=3hV*|8yMjR`0w)T77_#a^7-Kb7yU2{{OJVx5d7r;;r03f4k7yZE&UDR@BZ`Y2mJ{L_tyad1^EvA_9gcJ@fP9%CI9LK`"
        "04r^>=yO_=?m`w4*<6=4*l-+`waE%@EH;TAo2Va3j6ZU^!nNi6&UCW6budz_WSh;fdcpf1o{l_2o&NG03s6E3jhBV^a=<7_W|<-*$e^w6!r}"
        "8-t8>)0u2Wd9T@xp4C@C4@+b)L12y#e4f+QZ-q{BP4;~jH>jww;_vZ-*@&pF=?)%U5`TY0``}hbt1>gGY1rPcI6!Z=MCjbEX<m~z71o#8n2C"
        "(J_3-uWC1OovK0to8$+3`&269DZ42@LcE0q*_;1_%8R>i7C9A?EiI`3xBc|NG<@1PJ}_>oNxH`41Hr3liH9=mzi;-v#gj=Lqcn^CI>D81oAZ"
        "4iV@C{sRN_-vk5$4;lCo1R3lO2k-U;?)Cc+|MdaU01_$o^x6Fa^7{k+=nWO^4%h+kC*KV30PY<V`}^w}`~m_I583($<Ld|rBkLdW3jOf>>j("
        "T12l)&A>k$p|^$!al8W;K)*Y*(w{rvXa^77;l|JUE~<Oc8y2>ALN?ezcx1?v<S_xl0;_Ye^N|J~d64f_cF`2Er44hH4*3IHD(7yIrE`x*}m`"
        "~V2{@C4Qr)Bg_z2NL)K2MPh~1pyKU2@u^O{r>n0@aymIFY){s7!ULN|1tm_``7II_XGtI_VFqN|LFkyyAu%v`}+Oj?(+rw1n~gc3<MYE2k{9"
        "48}7^l2Lk~O`2*|i;tm%G^bG+J@c8!l3kUt#8v!B(3I7cH1Lyt_5B(P){_*!5?idL0`u_nE`4s^B_wWn$2p0ww_W}tO`1kuH",
        "3;6gG7b5=%<QD@B5%m1`2>KN9><#_*7x*Co4Ce9*1qUba_YC$4{{Qk96$c9l@(Ke7=M3`k?-LCJ1N0091l<M_=jRYJ7xoMD`3(LB`wS%$4+;"
        "16>j5kK?*9-8{_X_o7!Dc;5cc``1p@~AAQ}t&1Nz?&9t|1t>+uT^7Xa`X?eO;X5E1$9D+2cO>=Eeh0v87c1jYUY_s$ja;}!593<mJ{CIIXN7"
        "ythW=Nk74=kyN$`1rLn1o-p+3J3Z7`YHzoKI!`*0TlGo4f^XB@f7g^@&y<W_VfD^f%F0j2I?IH1`qNM6dNGy9~1Zv>H!l41^)i`(*OPb7wz`"
        "<+xrU!0tpWZDHjF~2mJ;G1sfUW0~rbQ7Y_Ob_P-GF1r_EW@Anc4+wBSb@bK;c)$QW#2oC-Z`~w6!0^|h;`Tgn%`w$5AC;#~Z=<@^d4FLb?@0"
        "jZc82cFf3<CfB>kS9;_w5@E1qt~M^Zf||@%Zuv@%sr5_y6%35A*{2=?4e=^AF+*^brFE?jHmC00|ct2O#hN>iOFQ;vW$k;QSTx`YHPo7xE4B"
        "D+=5P`ts=r&JOw;02%)i=^*t1@9O#e*Z~3l0S5rc2n!Ge?e+=w`40O5;{yWsAMohxAN>sb1@jC83<mxJ0s#pR{o(2O8|f7O2lN5w{tFWZ{{Q"
        "n13<w7A;|u@f`~&nD3=aGN^9t+?_5R}s^6S;@0q^DT^8fS<7!K+O{0<NM2H_C|@b>}y1_S*62k`3>6c7ph{Q>^^5ewez1q&D^1nvJ8`WE&R_"
        "WA+%^A6<v&kFbp6#xts4-NeW{QwpV{POh;?*Q-)^#JkZ76R-O_5ly~>k<0|=Josx1n>L#>hu)$2m}i5*B%W35)%3K^5_)#02To3`wa&H4d)L"
        "74Ft*k2L=cr`wRL2`4#T{`~V3O`u6nt77hsM6cZ#00rwL4?Dz-v82$za?*R29{0$P*_xt)E4h0nu=?C=b3=Iec1N;37`~LtV",
        "4AIUXH2LNd6ARc29rO^?|NbNk>iziT82au49_AMq9wQO|5FhO8@hJo+H}}6BBm@v54f4<P|1K0B)e9@<8u14A`r!x)CL$&N_bMFw^A96TFeB"
        "E<>E=J^{u~hE+Y%uN<Mk^03F+bu+VcwXIw&g~2>bN!8#ER+@h#sJL-6eU<pc-e2m$8HJtFwq_8TAJ;qT_>BAMvfAOZ;I{~HG83H#q9Hx}g>9"
        "tiCz7zGI$@Dug`A>f%q3^CCZI~Cmy{S*iy?#loP2_XFC5zn9t2@Loa?gB#Z`r*I@mm};P3+*B3<sZ}z07OQ~C>#<L3nM4=0MZ`v&JfDxD#!U"
        "3;R+w@+yyf<0|gQb8yETp11|p12^sC}59|ma?+5Y_^#TAS|MUV2&iElF?D_xh=Mw_`>=_IM0^SVpIPKl{>hAab3;6p8LF?%FD(~&iBN_hK_@"
        "CPWA>bP^5(oSZ{5T%;-tl<;6!qr|6WsLe{K@kowfhF`4g264IO+NS_9f~K*6+PY2^Q7q*BCDB91;dc0Snps3G(m{!TtN<u?P6iASLW65!?3>"
        "{OJDj-}m?l#}Xs;6Da>a%24I{|KtS&-1YST{{#mJB^D0q{KED7^64z><@+WX|K0?#M)mpP2;KbB{{QSO@!~BS1?tWc9~IX72lOrN1OE2e;_("
        "{_Bvl;05$^gM>lf!Azz)_2<OJ#i)cg1V`{=6`2G0B72g~;hF9_rU=IsIJ<{H=S$mbUf;QSEg0R*l1{}&So*Alzx3mp9L7TO9h2N2&1@b>@;;"
        "wkXq5C_5y^xqOGTLK033GEc__xtE63eM&q|LGnS>gnd)NZt7m7X{T0(KhKN{DJKZ-RcTH+Tk<~`4R>W!SgB)><#ny<;Nhk2{RJn%kTO94zL*"
        "RDD;>Y8z2w|)AGyM0}~k%1qa^I{@eY-1{ehFC-Ud#63Y+P;^PMTFY^fg9r@Ne;rIpH=o17T5y=fby#n~S83X<s2KE01BK!bD",
        "6x|=r`wt4u7_9I1|KIv678w2t1RnO{H7EoU6buRd>c89@^yJ|V54;8i)cpGrD*D$F3jhn!0qpQJ$_M!f*g6s%BM9QV;oAZc6anc4ECu}a@&*"
        "103JlH#7x?cI;wlXZ>kgC{<|`^8C-(yR>f!|n3k2L1&h^vo4k_ju4<#Mjf8a;y3HK)n;=erZ6UqJa_v#8j`X&+wA@A=w_UI_jEItVl?*&ERA"
        "MO&<1s~Jk0`nH*?CU}v)C&^;-M|6Z1qTD;ya(*!^6myF#RpCO{}Ar^0^0s1;WjAKR1xp-)gtWL_3J4P*5Ktts|^0l<M8A41py58ULqL!`zN;"
        "e2m8ti2oBsY4>204@y+}^1H;c69|a{Y{qpbu2M_$|>?$zx_5~E*LkB7~FaSN>9Tgn{74P;G8}|A71Qi!Q8}kep*C8(&;PCL_(d;D-%_-^sBR"
        "3a0_rLz~E$syb9s>9L>JzUV5)&2(6$0hJ8S?$x6XysK;>!{U2PXgR_$<fv{Us_m1L!KzB&7f|+b0wK3Et}y?%O2i*%JBz5fJGAG5K^C0xJO_"
        "#P{_L-51a20{{U4A>|7c1NR6C1?(fy5B}8u{{jPO^Wz8b?M({q^ceX5DG2rw0x$SKyc(n(`VjKX5-A}E2`|0u^b{T?!{N`=@g)u>%n%#j`~="
        "T5@ie>q@(T{^@5b{S2L0UfBoGfB7x@hL<{Sq7$t(i+9_K8@?DP!;BT?@N6*WQXJR9pW?jHX64FUTL8U^6&9rPu^;L7<n+Y0&K^b9UC00rhK8"
        "`mWE=ru*#IN9?F73&G&87=$f)f5gEA^0`mCK?j)J5U_%j~Nf^CBWtWGYaIr8z2nx|MUI5>J0JiElB|XSuo)M^Y#S=2H@>I>IeuF2LJ{p{5A0"
        "x$|W563jp=>9vT@RLJAQH2*B>!=^F6~4fga4<mUwj1|#qTEDz)g2pH-G@;LnNBKzz2^X&)Y^8V}cBk~zg8|2;L4HYcf8YBT7",
    )
    # Measured on a real library: the mean and standard deviation of a photo's likeness to the first direction,
    # and of the most to the three of places; and the likeness to the last above which a photo counts as undressed.
    cover_look = (0.0788, 0.0741)
    cover_place = (0.0592, 0.0698)
    cover_undressed = 0.15
    gpu_runtime = True  # wants GPU_DEPENDENCIES when there is a GPU; the tests' stand-in doesn't

    def image_embedder(self, models: Path, use_gpu: bool) -> SiglipImages:
        return SiglipImages(self.path(models, self.vision), self.side, use_gpu)

    def text_embedder(self, models: Path) -> SiglipTexts:
        return SiglipTexts(self, models)


# Folders in <data>/models of models used before: a build removes them once it has the current one.
RETIRED_MODELS = ("siglip2-base-patch16-224",)


class SiglipTexts:
    """Always on the CPU: one short text takes 40 ms there, and starting CUDA takes longer.

    Set up to hold little memory between texts, for `embed --serve`: 0.3 GB, where onnxruntime's defaults
    hold 1.3 GB. None of it changes a vector."""

    def __init__(self, model: Siglip2, models: Path):
        import numpy as np
        import onnxruntime as ort
        import sentencepiece

        self.length = model.text_tokens
        self.tokenizer = sentencepiece.SentencePieceProcessor(model_file=str(model.path(models, model.tokenizer)))
        options = ort.SessionOptions()
        options.log_severity_level = 3
        # Optimising the graph takes longer than it saves on a few runs.
        options.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
        # The CPU computes in 32 bits, so every run makes such a copy of the weights; the arena would keep it.
        options.enable_cpu_mem_arena = False
        # Else its threads go on taking CPU time after a run, waiting for the next. On battery, few of them (#841).
        few_threads(options, small=False)
        # The table stays in the file, mapped: of its 256,000 rows only those of the text's tokens are ever read.
        # (It starts at an odd byte. Only Gather uses it, which copies rows as bytes.)
        name, offset, shape = model.token_table
        table = np.memmap(model.path(models, model.text), np.float16, "r", offset, shape)
        self.table = ort.OrtValue.ortvalue_from_numpy(table)  # has to outlive the session
        options.add_initializer(name, self.table)
        self.session = ort.InferenceSession(model.path(models, model.text), options, providers=["CPUExecutionProvider"])

    def embed(self, texts: Iterable[str]) -> list[bytes]:
        import numpy as np

        vectors = []
        for text in texts:
            # The model was trained on lowercase text, ending in <eos> (1) and padded with <pad> (0).
            tokens = [*self.tokenizer.encode(text.lower())[:self.length - 1], 1]
            ids = np.zeros((1, self.length), dtype=np.int64)
            ids[0, :len(tokens)] = tokens
            vectors += pack(self.session.run(["pooler_output"], {"input_ids": ids})[0])
        with suppress(AttributeError):  # glibc's: gives what loading and running freed back to the system
            ctypes.CDLL(None).malloc_trim(0)
        return vectors


gentle = False  # `build --gentle`: on battery


def few_threads(options, small: bool = True, cpu: bool = True):
    """These onnxruntime options for every model; the small ones are those for text and faces. With a thread for each
    core, which is the default on the CPU, their threads mostly wait for each other, and use the CPU while they do: on
    24 threads, text then took 9 times the CPU and faces 16 times, and both were slower (#840). Describing photos does
    get faster with each core, but takes up to twice the CPU for it: too much on battery (#841).

    Waiting threads sleep for every model, on the GPU too: spinning, they took 1.8 to 3.5 times the CPU when describing
    photos, and were slower too on a busy machine, which is when the app indexes, at the lowest priority."""
    if cpu and gentle:
        options.intra_op_num_threads = min(BATTERY_THREADS, os.cpu_count() or 1)
    elif cpu and small and (os.cpu_count() or 1) >= 2 * READER_THREADS:
        options.intra_op_num_threads = READER_THREADS
    options.add_session_config_entry("session.intra_op.allow_spinning", "0")
    return options


def open_sessions(models: dict[Path, tuple[str, tuple[int, ...]]], use_gpu: bool, small: bool = False) -> tuple[list, str, str]:
    """onnxruntime sessions for these files (each with its input's name and shape), all on the GPU or
    all on the CPU, there with few_threads(); which of the two (cuda or cpu), and why not the GPU."""
    import numpy as np
    import onnxruntime as ort

    def start(provider: str, provider_options: dict) -> list:
        sessions = []
        for path, (name, shape) in models.items():
            options = ort.SessionOptions()
            options.log_severity_level = 3
            few_threads(options, small, cpu=provider == "CPUExecutionProvider")
            session = ort.InferenceSession(path, options, providers=[(provider, provider_options)])
            if session.get_providers()[0] != provider:  # onnxruntime falls back without an error
                raise RuntimeError(f"onnxruntime couldn't load {provider}")
            # A GPU that is out of memory or too old only fails once it has work.
            session.run(None, {name: np.zeros(shape, np.float32)})
            sessions.append(session)
        return sessions

    warning = ""
    if use_gpu:
        try:
            with redirect_stdout(sys.stderr):  # it prints what it can't load; standard output is for the events
                ort.preload_dlls(directory="")  # the CUDA libraries installed beside onnxruntime
            return start("CUDAExecutionProvider", {
                "gpu_mem_limit": GPU_MEMORY_LIMIT, "arena_extend_strategy": "kSameAsRequested"}), "cuda", ""
        except Exception as error:  # onnxruntime raises its own types, all plain Exceptions
            warning = f"CUDA didn't start, using the CPU: {last_line(error)}"
    return start("CPUExecutionProvider", {}), "cpu", warning


def load_square(side: int, path: str):
    """The model's own preprocessing: squash to a square, bilinear, scaled to -1..1."""
    import numpy as np
    from PIL import Image, ImageOps

    with Image.open(path) as image:
        image = ImageOps.exif_transpose(image).convert("RGB").resize((side, side), Image.Resampling.BILINEAR)
    return (np.asarray(image, dtype=np.float32) / 127.5 - 1).transpose(2, 0, 1)


class SiglipImages:
    def __init__(self, model: Path, side: int, use_gpu: bool):
        # Not a method: whoever decodes ahead holds it, and must not hold a GPU session that failed with it.
        self.load = partial(load_square, side)
        [self.session], self.provider, self.warning = open_sessions({model: ("pixel_values", (1, 3, side, side))}, use_gpu)
        # On a GPU the fastest size measured. A processor is as fast from 1 to 8 at 384 px, and holds 0.8 GB with 2
        # and 1.7 GB with 8.
        self.batch = 16 if self.provider == "cuda" else 2

    def embed(self, images: list) -> list[bytes]:
        import numpy as np

        return pack(self.session.run(["pooler_output"], {"pixel_values": np.stack(images)})[0])


def pack(vectors) -> list[bytes]:
    """Unit vectors as little-endian float16, so a dot product is the cosine similarity.

    int8 would halve the file, but a few outsized dimensions make its steps coarse enough
    to reorder close results; float16 returns the full-precision ranking."""
    import numpy as np

    vectors = vectors.astype(np.float32)
    vectors /= np.linalg.norm(vectors, axis=1, keepdims=True)
    return [row.tobytes() for row in vectors.astype("<f2")]


def similarities(query: bytes, vectors: list[bytes]) -> list[float]:
    try:
        import numpy as np
    except ImportError:  # the test runner's Python; far too slow for a real library
        unpack = struct.Struct(f"<{len(query) // 2}e").unpack
        return [sum(a * b for a, b in zip(unpack(query), unpack(vector))) for vector in vectors]
    rows = np.frombuffer(b"".join(vectors), dtype="<f2").reshape(len(vectors), -1).astype(np.float32)
    return (rows @ np.frombuffer(query, dtype="<f2").astype(np.float32)).tolist()


class PpOcr:
    """PP-OCRv6 small (Apache 2.0) through RapidOCR, whose package brings the model files.

    Reads Latin scripts, Chinese and Japanese. Its alphabet has no Cyrillic, Korean, Arabic or
    Thai, among others."""

    name = "pp-ocrv6-small"
    files = {
        "PP-OCRv6_det_small.onnx": "090f04abcd9d9a7498bc4ebf677e4cb9bdce1fe4197ddb7e529f1ef44e1ff94f",
        "PP-OCRv6_rec_small.onnx": "6f327246b50388f3c176ae304bd95767ea6dc0c9ae92153ef8cbe210b3c14884",
        "ch_ppocr_mobile_v2.0_cls_mobile.onnx": "e47acedf663230f8863ff1ab0e64dd2d82b838fceb5957146dab185a89d6215c",
    }

    def reader(self, use_gpu: bool) -> TextReader:
        return TextReader(self.files, use_gpu)


class TextReader:
    long_side = 2048  # of the medium size; RapidOCR shrinks anything larger than 2000 itself

    def __init__(self, files: dict[str, str], use_gpu: bool):
        import numpy as np
        import onnxruntime as ort
        import rapidocr

        for name, sha256 in files.items():
            if hashlib.sha256((Path(rapidocr.__file__).parent / "models" / name).read_bytes()).hexdigest() != sha256:
                raise RuntimeError(f"{name} is not the expected model")
        from rapidocr.inference_engine.onnxruntime.main import OrtInferSession

        ort.set_default_logger_severity(3)
        self.provider, self.warning = "cpu", ""
        options = {"Global.log_level": "critical"}
        # RapidOCR's own settings have no way to stop the spinning. It makes each session when that is first used.
        made = OrtInferSession._init_sess_opts
        OrtInferSession._init_sess_opts = staticmethod(
            lambda config: few_threads(made(config), cpu=not config.get("use_cuda", False)))
        try:
            if use_gpu:
                with redirect_stdout(sys.stderr):
                    ort.preload_dlls(directory="")
                cuda = "EngineConfig.onnxruntime.cuda_ep_cfg"
                try:
                    self.engine = rapidocr.RapidOCR(params=options | {
                        "EngineConfig.onnxruntime.use_cuda": True,
                        # The default times every algorithm for each new image size.
                        f"{cuda}.cudnn_conv_algo_search": "HEURISTIC",
                        f"{cuda}.arena_extend_strategy": "kSameAsRequested",
                        f"{cuda}.gpu_mem_limit": GPU_MEMORY_LIMIT})
                    # onnxruntime keeps the memory of each run for the next, but every photo and width of a line
                    # asks for blocks of another size: kept, they reach the limit after a few pages of text.
                    tidy = ort.RunOptions()
                    tidy.add_run_config_entry("memory.enable_memory_arena_shrinkage", "gpu:0")
                    for part in (self.engine._load_det_model(), self.engine._load_cls_model(), self.engine._load_rec_model()):
                        session = part.session.session
                        if session.get_providers()[0] != "CUDAExecutionProvider":
                            raise RuntimeError("onnxruntime couldn't load CUDAExecutionProvider")
                        session.run = partial(session.run, run_options=tidy)
                    self.engine(np.zeros((64, 64, 3), np.uint8))
                    self.provider = "cuda"
                except Exception as error:
                    self.warning = f"CUDA didn't start, using the CPU: {last_line(error)}"
            if self.provider == "cpu":
                self.engine = rapidocr.RapidOCR(params=options)
                self.engine._load_det_model()
                self.engine._load_cls_model()
                self.engine._load_rec_model()
        finally:
            OrtInferSession._init_sess_opts = staticmethod(made)

    @classmethod
    def load(cls, path: str):
        """The picture as RapidOCR takes it: blue, green, red. A cached medium can be a full-size original."""
        import numpy as np
        from PIL import Image, ImageOps

        with Image.open(path) as image:
            if (scale := cls.long_side / max(image.size)) < 1:
                size = [max(1, round(side * scale)) for side in image.size]
                image.draft(None, size)  # a JPEG is decoded at a fraction of its size
                image.thumbnail(size)
            return np.asarray(ImageOps.exif_transpose(image).convert("RGB"))[:, :, ::-1].copy()

    @staticmethod
    def size(image) -> tuple[int, int]:
        return image.shape[1], image.shape[0]

    def read(self, image) -> list[str]:
        """The lines of text, top to bottom."""
        from rapidocr.inference_engine.onnxruntime.main import ONNXRuntimeError

        try:
            return list(self.engine(image).txts or ())
        except Exception as error:
            if self.provider == "cuda" and isinstance(error, ONNXRuntimeError):
                raise  # the CPU may manage
            raise ReadFailed(str(error)) from error


class YuNet(HubModel):
    """Finds faces and five points in each (MIT)."""

    name = "yunet-2023mar"
    repo = "opencv/face_detection_yunet"
    revision = "3cc26e7f1014a5ee5d74a42acee58bafc9d0a310"
    files = (ModelFile("face_detection_yunet_2023mar.onnx", 232589,
                       "8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4"),)


class SFace(HubModel):
    """Turns a face into a vector that is similar for the same person (Apache 2.0)."""

    name = "sface-2021dec"
    repo = "opencv/face_recognition_sface"
    revision = "3d7082438a6e4551e840c9b2bb60b71e8da4b524"
    files = (ModelFile("face_recognition_sface_2021dec.onnx", 38696353,
                       "0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79"),)


class Faces:
    """YuNet and SFace, from OpenCV's model zoo."""

    name = "yunet-sface-1"  # change it with anything that changes which faces are found or their vectors
    parts = (YuNet(), SFace())

    def downloaded(self, models: Path) -> bool:
        return self.missing_bytes(models) == 0

    def missing_bytes(self, models: Path) -> int:
        return sum(part.missing_bytes(models) for part in self.parts)

    def download(self, models: Path, report: Callable[[dict], None]) -> None:
        for part in self.parts:
            part.download(models, report)

    def reader(self, models: Path, use_gpu: bool) -> FaceReader:
        return FaceReader(*(part.path(models, part.files[0]) for part in self.parts), use_gpu)


Face = namedtuple("Face", "x y width height score vector")  # in pixels of the image it was found in


class FaceReader:
    side = 640  # YuNet's input
    tiled_side = 1200
    least_score = 0.7  # of YuNet; lower finds faces in foliage and clouds
    least_width = 16  # below this SFace no longer tells people apart
    # Where SFace expects the eyes, the nose and the corners of the mouth in its 112x112 input.
    points = ((38.2946, 51.6963), (73.5318, 51.5014), (56.0252, 71.7366), (41.5493, 92.3655), (70.7299, 92.2041))

    def __init__(self, detector: Path, embedder: Path, use_gpu: bool):
        import numpy as np

        [self.detector, self.embedder], self.provider, self.warning = open_sessions(
            {detector: ("input", (1, 3, self.side, self.side)), embedder: ("data", (1, 3, 112, 112))}, use_gpu, small=True)
        cells = []
        for stride in (8, 16, 32):
            rows, columns = np.mgrid[:self.side // stride, :self.side // stride]
            cells.append(np.stack([columns.ravel(), rows.ravel(), np.full(rows.size, stride)], axis=1))
        self.cells = np.concatenate(cells).astype(np.float32)

    load = staticmethod(TextReader.load)
    size = staticmethod(TextReader.size)

    def read(self, image) -> list[Face]:
        """The faces large enough to tell people apart, largest first."""
        import cv2

        try:
            return self._read(image)
        except (cv2.error, ValueError) as error:
            raise ReadFailed(str(error)) from error
        except Exception as error:
            if self.provider == "cuda":
                raise  # the CPU may manage
            raise ReadFailed(str(error)) from error

    def _read(self, image) -> list[Face]:
        import cv2
        import numpy as np

        long_side = max(image.shape[:2])
        # A thumbnail is enlarged a little, which finds more of its small faces.
        found = [self._detect(image, min(self.side / long_side, 1.5))]
        if long_side > 1.25 * self.side:  # and a large picture loses its small ones when shrunk that much
            scale = min(self.tiled_side / long_side, 1)
            small = self._detect(image, scale)
            # A larger face may be cut by the edge of a part. The first look has found it whole.
            found.append(small[small[:, 2:4].max(axis=1) * scale <= 2 * self.side - self.tiled_side])
        found = np.concatenate(found)
        kept = cv2.dnn.NMSBoxes(found[:, :4].tolist(), found[:, 14].tolist(), self.least_score, 0.3)
        faces = []
        for row in found[np.asarray(kept, dtype=int).ravel()]:
            if row[2] >= self.least_width:
                x, y, width, height = np.rint(row[:4]).astype(int).tolist()
                faces.append(Face(x, y, width, height, round(float(row[14]), 3), self._embed(image, row[4:14].reshape(5, 2))))
        return sorted(faces, key=lambda face: -face.width * face.height)

    def _detect(self, image, scale: float):
        """Rows of x, y, width, height, the five points and the score, as OpenCV's FaceDetectorYN. A picture
        larger than the input at this scale is looked at in overlapping parts."""
        import cv2
        import numpy as np

        height, width = (max(1, round(side * scale)) for side in image.shape[:2])
        if scale != 1:
            image = cv2.resize(image, (width, height), interpolation=cv2.INTER_AREA if scale < 1 else cv2.INTER_LINEAR)
        rows = []
        for top in sorted({0, max(0, height - self.side)}):
            for left in sorted({0, max(0, width - self.side)}):
                part = image[top:top + self.side, left:left + self.side]
                canvas = np.zeros((1, 3, self.side, self.side), np.float32)
                canvas[0, :, :part.shape[0], :part.shape[1]] = part.transpose(2, 0, 1)
                outputs = self.detector.run(None, {"input": canvas})
                sure, there, box, points = (np.concatenate(outputs[i:i + 3], axis=1)[0] for i in (0, 3, 6, 9))
                scores = np.sqrt(np.clip(sure[:, 0], 0, 1) * np.clip(there[:, 0], 0, 1))
                good = scores >= self.least_score
                cell, stride = self.cells[good, :2], self.cells[good, 2:]
                size = np.exp(box[good, 2:]) * stride
                corner = (cell + box[good, :2]) * stride - size / 2 + (left, top)
                points = (points[good].reshape(-1, 5, 2) + cell[:, None]) * stride[:, None] + (left, top)
                rows.append(np.concatenate([corner / scale, size / scale, points.reshape(-1, 10) / scale,
                                            scores[good, None]], axis=1))
        return np.concatenate(rows)

    def _embed(self, image, points) -> bytes:
        """The face turned, scaled and moved so that its points are where SFace expects them."""
        import cv2
        import numpy as np

        target = np.array(self.points)
        middle, target_middle = points.mean(axis=0), target.mean(axis=0)
        a, b = points - middle, target - target_middle
        turn = np.array([(a * b).sum(), (a[:, 0] * b[:, 1] - a[:, 1] * b[:, 0]).sum()]) / (a * a).sum()
        matrix = np.array([[turn[0], -turn[1]], [turn[1], turn[0]]])
        face = cv2.warpAffine(image, np.c_[matrix, target_middle - matrix @ middle], (112, 112))
        pixels = face[:, :, ::-1].transpose(2, 0, 1)[None].astype(np.float32)
        return pack(self.embedder.run(None, {"data": pixels})[0])[0]


class Reader(HubModel):
    """Qwen3-VL-Reranker-2B (Apache 2.0): says how likely a photo answers a question (#994). GPU only.

    What it runs is one file made here from the published weights (chitra_reader.py), which are then deleted: half the
    size, and no one has to host it. Its folder has all there is of it; deleting that removes it."""

    name = "qwen3-vl-reranker-2b"
    repo = "Qwen/Qwen3-VL-Reranker-2B"
    revision = "4bd860ac4f15ad1897a214615cccc700f8f71818"
    weights = ModelFile("model.safetensors", 4255140312, "466ec01961061e9d7f804b4fb1625fb6f406106cd1567e026096d4736fa9d5b9")
    tokenizer = ModelFile("tokenizer.json", 11422654, "aeb13307a71acd8fe81861d94ad54ab689df773318809eed3cbe794b4492dae4")
    files = (tokenizer, weights)
    # The same bytes on every computer, whatever numpy, onnx and protobuf: all its sums are exact or rounded as IEEE 754
    # says. The one that names the other comes last, so with it there, both are.
    made_files = (ModelFile("reader.onnx.data", 2257932288, "7ad0868a01cd89040965212e1679355ada1eceab067ae4f721555adec3028bd4"),
                  ModelFile("reader.onnx", 435163, "734add07cf588af61efe1556faccdd018062b57742934338c0958a7b67863d83"))
    # What it says of the picture that chitra_reader.py draws, recorded with READER_DEPENDENCIES on an RTX 4060 Ti. Other
    # hardware and batch sizes move a p by up to 0.05; a GPU that computes wrongly lands elsewhere, or on one value for both.
    known = (("a red disc on a white background", 0.74), ("a dog on a beach", 0.24))
    margin = 0.1
    session_memory = 3 << 30  # of the GPU: what onnxruntime may take
    gpu_memory = 7 << 29  # 3.5 GB: that and what CUDA itself takes
    gpu_runtime = True

    layers = 52  # that making it goes through

    def wanted(self, models: Path) -> tuple[ModelFile, ...]:
        """Not the weights, once the file is made from them."""
        return tuple(f for f in self.files if f != self.weights or not self.made(models))

    def left_bytes(self, models: Path) -> int:
        """missing_bytes() without what an interrupted download left."""
        left = 0
        for file in self.wanted(models):
            # Before the file itself, whose name it may be given meanwhile.
            part = size_of(self.partial(self.path(models, file))) or 0
            if not self.here(models, file):
                left += file.size - (part if part <= file.size else 0)  # a longer one is of no use
        return left

    def made(self, models: Path) -> bool:
        """By their sizes, which another graph's files may share: those don't count while ready.json names that."""
        graph = self.versions()["graph"]
        return self.marked(models).get("graph", graph) == graph and all(self.here(models, file) for file in self.made_files)

    def marker(self, models: Path) -> Path:
        return self.path(models, self.weights).with_name("ready.json")

    def versions(self) -> dict:
        """Another graph needs the weights again; another runtime only the self-check. The date is part of that: it decides
        which CUDA libraries onnxruntime gets."""
        return {"graph": [file.sha256 for file in self.made_files], "runtime": [*READER_DEPENDENCIES, EXCLUDE_NEWER]}

    def marked(self, models: Path) -> dict:
        """What ready.json says; nothing when it isn't there or is damaged."""
        try:
            marked = json.loads(self.marker(models).read_text())
        except (OSError, ValueError):
            return {}
        return marked if isinstance(marked, dict) else {}

    def ready(self, models: Path) -> bool:
        return self.marked(models) == self.versions() and self.made(models) and self.here(models, self.tokenizer)

    def drop_others(self, models: Path) -> None:
        """Removes what is of no use, for its space: made files that aren't those, as another version's may be of the same
        size, and a `.part` longer than its file."""
        for file in self.files:
            part = self.partial(self.path(models, file))
            if (size_of(part) or 0) > file.size:
                part.unlink()
        for file in self.made_files:
            if (path := self.path(models, file)).is_file() and not self.is_it(path, file):
                path.unlink()

    @staticmethod
    def is_it(path: Path, file: ModelFile) -> bool:
        with open(path, "rb") as content:
            return hashlib.file_digest(content, "sha256").hexdigest() == file.sha256

    def make(self, models: Path, step: Callable[[int], None]) -> None:
        folder = self.marker(models).parent
        making = folder / "making"
        making.mkdir()
        self.convert(self.path(models, self.weights), self.path(models, self.tokenizer), making, step)
        for file in self.made_files:
            if not self.is_it(making / file.name, file):
                raise IndexFailure("self_check_failed", f"{file.name} didn't come out as expected")
        for file in self.made_files:
            os.replace(making / file.name, folder / file.name)

    def convert(self, weights: Path, tokenizer: Path, folder: Path, step: Callable[[int], None]) -> None:
        import chitra_reader

        chitra_reader.make(weights, tokenizer, folder, step)

    def session(self, models: Path):
        import chitra_reader

        return chitra_reader.Session(self.marker(models).parent, self.path(models, self.tokenizer), self.session_memory)


def last_line(error: Exception) -> str:
    return (str(error).strip().splitlines() or [type(error).__name__])[-1]  # RapidOCR's hold a traceback


class Session:
    """A model that starts on the GPU when it may, and moves to the CPU for good if that fails."""

    def __init__(self, start: Callable[[bool], object], use_gpu: bool, report: Callable[[dict], None]):
        self.start, self.report = start, report
        self.model = start(use_gpu)
        if self.model.warning:
            report({"event": "warning", "code": "gpu_runtime", "message": self.model.warning})

    @property
    def provider(self) -> str:
        return self.model.provider

    def run(self, method: str, *args):
        try:
            return getattr(self.model, method)(*args)
        except ReadFailed:
            raise
        except Exception as error:  # e.g. other programs took the GPU's memory
            if self.provider != "cuda":
                raise
            self.report({"event": "warning", "code": "gpu_runtime",
                         "message": f"The GPU failed, using the CPU from here on: {last_line(error)}"})
        self.model = self.start(False)
        return getattr(self.model, method)(*args)


# --- the GPU runtime -------------------------------------------------------------------------

OLD_DRIVER = "the NVIDIA driver is older than version 580"
OLD_GPU = "the NVIDIA GPU is older than the GTX 16 and RTX 20 series"


def gpu_problem() -> str | None:
    """None when an NVIDIA GPU can run the model, otherwise why not. Loads only the driver."""
    try:
        cuda = ctypes.CDLL("libcuda.so.1")
    except OSError:
        return "no NVIDIA driver"
    version, count = ctypes.c_int(), ctypes.c_int()
    if cuda.cuInit(0) != 0 or cuda.cuDeviceGetCount(ctypes.byref(count)) != 0 or count.value < 1:
        return "no usable NVIDIA GPU"
    if cuda.cuDriverGetVersion(ctypes.byref(version)) != 0 or version.value < MIN_CUDA_VERSION:
        return OLD_DRIVER
    device, major, minor = ctypes.c_int(), ctypes.c_int(), ctypes.c_int()
    # CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR and _MINOR. A GPU that doesn't say gets its chance.
    if cuda.cuDeviceGet(ctypes.byref(device), 0) == 0 and cuda.cuDeviceGetAttribute(ctypes.byref(major), 75, device) == 0 \
            and cuda.cuDeviceGetAttribute(ctypes.byref(minor), 76, device) == 0 \
            and (major.value, minor.value) < MIN_COMPUTE_CAPABILITY:
        return OLD_GPU
    return None


def gpu_memory() -> tuple[int, int] | None:
    """(free, all) bytes of the GPU that CUDA would use; None when the driver doesn't say. Takes none of it."""
    device, handle, bus, memory = ctypes.c_int(), ctypes.c_void_p(), ctypes.create_string_buffer(32), (ctypes.c_ulonglong * 3)()
    try:
        cuda, nvml = ctypes.CDLL("libcuda.so.1"), ctypes.CDLL("libnvidia-ml.so.1")
        if cuda.cuInit(0) or cuda.cuDeviceGet(ctypes.byref(device), 0) or cuda.cuDeviceGetPCIBusId(bus, len(bus), device) \
                or nvml.nvmlInit_v2() or nvml.nvmlDeviceGetHandleByPciBusId_v2(bus, ctypes.byref(handle)) \
                or nvml.nvmlDeviceGetMemoryInfo(handle, ctypes.byref(memory)):
            return None
        nvml.nvmlShutdown()
    except (OSError, AttributeError):
        return None
    return memory[1], memory[0]


GPU_PROBE = ("python", "-c", "import onnxruntime")


def uv_path() -> str | None:
    return os.environ.get("UV") or shutil.which("uv")


def gpu_env() -> dict[str, str]:
    return {k: v for k, v in os.environ.items() if k != "VIRTUAL_ENV"} | {GPU_ENV_MARKER: "1"}


def on_gpu_runtime(*command: str, offline: bool = False, dependencies: list[str] = GPU_DEPENDENCIES) -> list[str]:
    return [uv_path(), "run", *(["--offline"] if offline else []), "--isolated", "--no-project",
            "--python", f"{sys.version_info.major}.{sys.version_info.minor}", "--exclude-newer", EXCLUDE_NEWER,
            *(arg for dep in dependencies for arg in ("--with", dep)), *command]


def gpu_runtime_downloaded(dependencies: list[str] = GPU_DEPENDENCIES) -> bool:
    """Whether these start without the network. A fraction of a second either way."""
    return bool(uv_path()) and subprocess.run(on_gpu_runtime(*GPU_PROBE, offline=True, dependencies=dependencies), env=gpu_env(),
                                              capture_output=True).returncode == 0


def become(argv: list[str], dependencies: list[str]) -> None:
    """Replace this process with the same command on these dependencies, which have to be here."""
    os.execve(uv_path(), on_gpu_runtime("python", str(Path(__file__).resolve()), *argv, offline=True, dependencies=dependencies),
              gpu_env())


def restart_on_gpu_runtime(argv: list[str], report: Callable[[dict], None], dependencies: list[str] = GPU_DEPENDENCIES) -> str:
    """The same, after downloading them if need be. Returns only if it can't, with the reason."""
    if not uv_path():
        return "uv not found"
    if not gpu_runtime_downloaded(dependencies):
        report({"event": "gpu_runtime_download"})
        if subprocess.run(on_gpu_runtime(*GPU_PROBE, dependencies=dependencies), env=gpu_env(),
                          stdout=subprocess.DEVNULL).returncode != 0:
            return "The GPU runtime couldn't be installed"
    become(argv, dependencies)


# --- the catalog (read only) -----------------------------------------------------------------

class ImageFile(namedtuple("ImageFile", "rendition key path")):
    """An image to read text or faces from. rendition: medium, original or thumb. key: what the first two are
    cached under, to tell when the photo has another one."""

    def fingerprint(self) -> str | None:
        """Differs once the file is downloaded again. None when it has left the cache."""
        try:
            info = os.stat(self.path)
        except OSError:
            return None
        return f"{self.key}|{info.st_size}|{info.st_mtime_ns}"


@dataclass(frozen=True, slots=True)
class Photo:
    source_id: str
    asset_id: str
    image_key: int  # changes when iCloud has a new thumbnail, i.e. the photo was edited
    screenshot: bool
    video: bool
    # Where its images may be, best first, relative to the cache.
    thumbs: tuple[str, ...]
    previews: tuple[str, ...]
    larger: tuple[ImageFile, ...]
    larger_keys: tuple[str, ...]  # the keys those may have now, cached or not

    @property
    def id(self) -> tuple[str, str]:
        return self.source_id, self.asset_id


def live_photos(catalog: Path) -> list[Photo]:
    return live_photos_since(catalog, frozenset(), None)[0]


def live_photos_since(catalog: Path, only: Set[str], since: int | None) -> tuple[list[Photo], int, list[tuple[str, str]]]:
    """Every photo and video the index may hold, or those with an ID in `only` if it has any, newest first; the
    highest rowid there is: a photo that a sync adds later gets a higher one, and keeps it; and the IDs of all that
    came after rowid `since`. Cache keys as in CacheManager::lookupKeys."""
    # Each of those named is looked up. CROSS JOIN, as SQLite would else go through every live photo for them.
    listed, named, ids = ("json_each(?) n CROSS JOIN ", " AND a.asset_id = n.value", [json.dumps([*only])]) if only else ("", "", [])
    sql = f"""
        SELECT a.source_id, a.asset_id, a.key, a.media_kinds, a.edited_checksum, a.composite, a.video, a.original,
               t.rel_path, c.rel_path, p.rel_path, d.rel_path, e.rel_path, o.rel_path, q.rel_path
        FROM (SELECT a.source_id, a.asset_id, a.capture_epoch_ms, a.media_kinds, a.edited_checksum,
                     a.source_id || '|' || a.asset_id AS composite,
                     COALESCE(NULLIF(a.edited_thumb_checksum, ''), NULLIF(m.thumb_checksum, ''),
                              a.source_id || '|' || a.asset_id) AS key,
                     COALESCE(m.item_type, 'image') = 'video' AS video,
                     -- The app, too, shows a cached original when there is no medium. NULL: not this photo's.
                     CASE WHEN a.has_adjustments = 0 AND COALESCE(m.item_type, 'image') != 'video'
                          THEN COALESCE(m.original_checksum, '') END AS original
              FROM {listed}assets a
              LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
              WHERE a.source_id = ? AND a.is_deleted = 0 AND a.is_hidden = 0{named}) a
        LEFT JOIN cache_entries t ON t.cache_key = a.key AND t.tier = 'thumb'
        LEFT JOIN cache_entries c ON c.cache_key = a.composite AND c.tier = 'thumb'
        LEFT JOIN cache_entries p ON p.cache_key = a.key AND p.tier = 'preview'
        LEFT JOIN cache_entries d ON d.cache_key = a.edited_checksum AND d.tier = 'display'
        LEFT JOIN cache_entries e ON e.cache_key = a.composite AND e.tier = 'display'
        LEFT JOIN cache_entries o ON o.cache_key = a.original AND o.tier = 'original'
        LEFT JOIN cache_entries q ON q.cache_key = a.composite AND q.tier = 'original' AND a.original IS NOT NULL
        ORDER BY a.capture_epoch_ms DESC, a.asset_id"""

    def photo(source, asset, key, kinds, edited, composite, video, original, thumb, own_thumb, preview,
              medium, own_medium, original_file, own_original) -> Photo:
        larger = [("medium", edited, medium), ("medium", composite, own_medium)]
        if original is not None:
            larger += [("original", original and f"original:{original}", original_file),
                       ("original", f"original:{composite}", own_original)]
        return Photo(source, asset, key_hash(key), bool(kinds & SCREENSHOT), bool(video or kinds & VIDEO),
                     some(thumb, own_thumb), some(preview), tuple(ImageFile(*file) for file in larger if file[2]),
                     some(*(key for _, key, _ in larger)))

    try:
        with closing(sqlite3.connect(f"{catalog.resolve().as_uri()}?mode=ro", uri=True, timeout=30)) as db:
            db.execute("BEGIN")  # all of the same moment, or a photo that comes in between counts twice
            newest, = db.execute("SELECT COALESCE(MAX(rowid), 0) FROM assets").fetchone()
            later = db.execute("SELECT source_id, asset_id FROM assets NOT INDEXED WHERE rowid > ? AND source_id = ? "
                               "AND is_deleted = 0 AND is_hidden = 0", (since, SOURCE)).fetchall()
            return [photo(*row) for row in db.execute(sql, (*ids, SOURCE))], newest, later
    except sqlite3.Error as error:
        raise IndexFailure("catalog_unavailable", f"Can't read {catalog}: {error}") from error


def some(*paths: str | None) -> tuple[str, ...]:
    return tuple(dict.fromkeys(filter(None, paths)))


def key_hash(key: str) -> int:
    return int.from_bytes(hashlib.sha256(key.encode()).digest()[:8], "big", signed=True)


def cached_image(cache: Path, paths: tuple[str, ...]) -> str | None:
    for rel in paths:
        if not os.path.isabs(rel) and ".." not in rel.split("/") and os.path.isfile(path := os.path.join(cache, rel)):
            return path
    return None


def larger_images(cache: Path, photo: Photo) -> list[ImageFile]:
    """What is cached of its medium size and, unless it was edited, its original; best first."""
    files = []
    for file in photo.larger:
        if file.rendition == "original" and not file.path.lower().endswith(READABLE_ORIGINALS):
            continue
        if path := cached_image(cache, (file.path,)):
            files.append(file._replace(path=path))
    return files


PET = 3  # their people.detection_type; never matched by face


def reference_crops(catalog: Path) -> list[str]:
    """The cached face crops of the people with a name, merges followed as in query::Catalog::readPeople."""
    try:
        with closing(sqlite3.connect(f"{catalog.resolve().as_uri()}?mode=ro", uri=True, timeout=30)) as db:
            db.execute("BEGIN")
            return [crop for crop, _ in named_crops(db, named_people(db))]
    except sqlite3.Error as error:
        raise IndexFailure("catalog_unavailable", f"Can't read {catalog}: {error}") from error


def named_people(db: sqlite3.Connection, schema: str = "main") -> dict[str, str]:
    """Every person whose merges end at someone with a name who isn't a pet, with that one."""
    if not db.execute(f"SELECT 1 FROM {schema}.sqlite_schema WHERE name = 'people'").fetchone():
        return {}  # a catalog that Chitra hasn't upgraded yet
    people = {person: (named, target) for person, named, target in db.execute(
        "SELECT person_id, (full_name <> '' OR display_name <> '') AND detection_type IS NOT ?, merge_target "
        f"FROM {schema}.people WHERE source_id = ?", (PET, SOURCE))}

    def root(person: str) -> str:
        at, seen = person, set()
        while at in people and people[at][1] in people:
            if at in seen:
                return person  # a circle counts as no merge
            seen.add(at)
            at = people[at][1]
        return at

    return {person: at for person in people if (at := root(person)) in people and people[at][0]}


def named_crops(db: sqlite3.Connection, named: dict[str, str], schema: str = "main") -> list[tuple[str, str]]:
    """The cached reference pictures of the people `named`, and whose each is."""
    if not db.execute(f"SELECT 1 FROM {schema}.sqlite_schema WHERE name = 'face_crops'").fetchone():
        return []
    return [(crop, named[person]) for person, crop in db.execute(
        f"SELECT person_id, crop_id FROM {schema}.face_crops WHERE source_id = ? AND cached ORDER BY crop_id", (SOURCE,))
        if person in named]


def crop_file(cache: Path, crop: str) -> ImageFile:
    """As face_crop_rel_path in the sidecar's db.py."""
    digest = hashlib.sha256(f"{SOURCE}|{crop}".encode()).hexdigest()
    return ImageFile("crop", crop, os.path.join(cache, "faces", digest[:2], digest[2:4], f"{digest}.jpg"))


# --- the index -------------------------------------------------------------------------------

# Text in photos (#445): what was decided for each photo, and what was read, by ocr.id.
# state: read, skipped (unlikely to hold text), failed (no readable image) or waiting (to be read). A skipped one is
# read too, last and from what is cached (#993): model then says by what, and rendition is NULL if it couldn't be
# decoded. It stays skipped, as that also says that no larger image is worth a download, and counts in its cover score.
# rendition: what it was read from: medium, original or thumb. medium_key is the ImageFile.key of the first two.
# bad_medium: the fingerprints, one a line, of those (originals too) that couldn't be decoded, so that they
# aren't tried again.
OCR_TABLE = """CREATE TABLE ocr (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL,
    state TEXT NOT NULL, image_key INTEGER NOT NULL, rule TEXT NOT NULL, model TEXT, rendition TEXT, medium_key TEXT,
    width INTEGER, height INTEGER, bad_medium TEXT, UNIQUE (source_id, asset_id))"""

# Faces (#446): what is known of each photo, as above, and the faces found in it, by face_photos.id. The
# box is in pixels of the image it was found in, whose size is face_photos.width and height.
# face_crops: the reference pictures of the people with a name. file: ImageFile.fingerprint. vector: NULL
# when no face was found.
FACE_TABLES = {
    "face_photos": """CREATE TABLE face_photos (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL,
    state TEXT NOT NULL, image_key INTEGER NOT NULL, model TEXT NOT NULL, rendition TEXT, medium_key TEXT,
    width INTEGER, height INTEGER, bad_medium TEXT, UNIQUE (source_id, asset_id))""",
    "faces": """CREATE TABLE faces (photo INTEGER NOT NULL, n INTEGER NOT NULL, x INTEGER NOT NULL, y INTEGER NOT NULL,
    width INTEGER NOT NULL, height INTEGER NOT NULL, score REAL NOT NULL, vector BLOB NOT NULL,
    PRIMARY KEY (photo, n)) WITHOUT ROWID""",
    "face_crops": """CREATE TABLE face_crops (crop_id TEXT PRIMARY KEY, file TEXT NOT NULL, model TEXT NOT NULL,
    vector BLOB) WITHOUT ROWID""",
}

# How good a photo is as a cover (#843), added to face_photos by score_covers; NULL look: not scored. look:
# points the app adds to its own. place: more of them, for tiles that show a place. focus_x, focus_y: what a
# tile should crop around, in percent of the picture; NULL without faces. ALTER TABLE adds them, as a changed
# CREATE TABLE text above would drop the faces, which took hours to find.
COVER_COLUMNS = ("look", "place", "focus_x", "focus_y")
# The model's part is in its cover_* attributes.
LOOK_POINTS = 75            # a standard deviation of look
PLACE_POINTS = 150          # and of place,
PLACE_MOST = 600            # which is at most this either way
TEXT_PENALTY = 600          # a screenshot, or likely to hold text
UNDRESSED_PENALTY = 3000    # more than all that the app and place can add
FOCUS_FACE = 0.7            # faces at least this high, as a share of the highest, are what a crop goes by
COVER_CHUNK = 4096          # photos scored in one transaction


def add_cover_columns(db: sqlite3.Connection) -> None:
    have = {name for _, name, *_ in db.execute("PRAGMA table_info(face_photos)")}
    for column in COVER_COLUMNS:
        if column not in have:
            db.execute(f"ALTER TABLE face_photos ADD COLUMN {column} INTEGER")


def with_cover_columns(create: str) -> str:
    """What sqlite_schema holds for face_photos, made by `create`, once add_cover_columns has run."""
    with closing(sqlite3.connect(":memory:")) as db:
        db.execute(create)
        add_cover_columns(db)
        return db.execute("SELECT sql FROM sqlite_schema WHERE name = 'face_photos'").fetchone()[0]


# Who each face is (#679), decided for all of them at once at the end of a build (name_faces): only faces with a
# name have a row. person: the people.person_id it went to, merges followed then. score: how sure, as a likeness.
# meta `names` holds the face model they are of, `names_inputs` the fingerprint of what they were made from; writing
# a photo's faces removes its rows and that fingerprint, so the next build names the faces again.
NAMES_TABLE = """CREATE TABLE face_names (photo INTEGER NOT NULL, n INTEGER NOT NULL, person TEXT NOT NULL,
    score REAL NOT NULL, PRIMARY KEY (photo, n)) WITHOUT ROWID"""


# The links of the last naming (#679), so that the next works out again only those that may have changed (Links):
# one row, `made` saying what they are of (stored_links), and arrays of each dated face named then: its photo and n,
# year, and the fingerprint of its vector (fingerprints); and of each of its links (src, dst: places in those arrays,
# likeness). Kept by what the faces are, not by whoever writes them: no write to faces needs to know of it.
LINKS_TABLE = """CREATE TABLE face_links (made TEXT NOT NULL, photo BLOB NOT NULL, n BLOB NOT NULL, year BLOB NOT NULL,
    sig BLOB NOT NULL, src BLOB NOT NULL, dst BLOB NOT NULL, likeness BLOB NOT NULL)"""


class Index:
    """<data>/index.db: one row per photo and what built them. Safe to delete at any time."""

    def __init__(self, path: Path, model):
        self.path = path
        self.meta = {"format_version": str(FORMAT_VERSION), "model": model.name, "revision": model.revision,
                     "dim": str(model.dim), "dtype": "float16"}

    def state(self) -> str:
        """ok, missing, or mismatch (another model or version, or not an index at all)."""
        if not self.path.exists():
            return "missing"
        return "ok" if self.meta.items() <= self.stored_meta().items() else "mismatch"

    def stored_meta(self) -> dict[str, str]:
        """What built the file; empty when it is not an index."""
        try:
            with closing(self.open()) as db:
                return dict(db.execute("SELECT key, value FROM meta"))
        except sqlite3.OperationalError as error:
            if "no such table" in str(error):  # killed before the first transaction, or not ours
                return {}
            raise
        except sqlite3.DatabaseError:
            return {}

    def open(self) -> sqlite3.Connection:
        return sqlite3.connect(f"{self.path.resolve().as_uri()}?mode=ro", uri=True, timeout=30)

    def open_for_build(self) -> sqlite3.Connection:
        if self.path.exists():
            stored = self.stored_meta()
            if any(stored.get(key) != self.meta[key] for key in ("format_version", "dtype")):
                self.remove()
        db = sqlite3.connect(self.path, timeout=30)
        db.execute("PRAGMA page_size = 8192")  # five float16 vectors a page; 4096 wastes a quarter
        db.execute("PRAGMA journal_mode = WAL")  # queries keep working during a build
        db.execute("PRAGMA synchronous = NORMAL")
        with db:
            db.execute("BEGIN")
            db.execute("CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)")
            db.execute("CREATE TABLE IF NOT EXISTS embeddings (source_id TEXT NOT NULL, asset_id TEXT NOT NULL, "
                       "image_key INTEGER NOT NULL, vector BLOB NOT NULL, rendition TEXT, PRIMARY KEY (source_id, asset_id))")
            if not has_renditions(db):
                db.execute("ALTER TABLE embeddings ADD COLUMN rendition TEXT")
            if db.execute("SELECT sql FROM sqlite_schema WHERE name = 'ocr'").fetchone() != (OCR_TABLE,):
                db.execute("DROP TABLE IF EXISTS ocr")
                db.execute("DROP TABLE IF EXISTS ocr_text")
                db.execute("DELETE FROM meta WHERE key = 'ocr'")
                db.execute(OCR_TABLE)
                db.execute("CREATE VIRTUAL TABLE ocr_text USING "
                           "fts5(text, tokenize = 'unicode61 remove_diacritics 2', prefix = '2 3')")
            for table, sql in FACE_TABLES.items():
                made = [(sql,), (with_cover_columns(sql),)] if table == "face_photos" else [(sql,)]
                if db.execute("SELECT sql FROM sqlite_schema WHERE name = ?", (table,)).fetchone() not in made:
                    for other in FACE_TABLES:
                        db.execute(f"DROP TABLE IF EXISTS {other}")
                    db.execute("DELETE FROM meta WHERE key = 'faces'")
                    for create in FACE_TABLES.values():
                        db.execute(create)
                    db.execute("DROP TABLE IF EXISTS face_names")  # of the faces that are gone
                    break
            add_cover_columns(db)
            if db.execute("SELECT sql FROM sqlite_schema WHERE name = 'face_names'").fetchone() != (NAMES_TABLE,):
                db.execute("DROP TABLE IF EXISTS face_names")
                db.execute("DELETE FROM meta WHERE key IN ('names', 'names_inputs')")
                db.execute(NAMES_TABLE)
            if db.execute("SELECT sql FROM sqlite_schema WHERE name = 'face_links'").fetchone() != (LINKS_TABLE,):
                db.execute("DROP TABLE IF EXISTS face_links")
                db.execute(LINKS_TABLE)
            if not db.execute("SELECT 1 FROM sqlite_schema WHERE name = 'lacking'").fetchone():
                # The photos that meta `lacking` counts: those without a vector of the picture they have now.
                db.execute("CREATE TABLE lacking (source_id TEXT NOT NULL, asset_id TEXT NOT NULL, "
                           "PRIMARY KEY (source_id, asset_id)) WITHOUT ROWID")
                db.execute("DELETE FROM meta WHERE key IN ('newest', 'lacking')")  # counted again by a build of all
            if not self.meta.items() <= dict(db.execute("SELECT key, value FROM meta")).items():
                # New, or another model's: its vectors are of no use. The text and faces don't depend on it, and
                # took downloads and hours.
                db.execute("DELETE FROM embeddings")
                db.execute("DELETE FROM meta WHERE key IN ('newest', 'lacking')")  # counted again by a build of all
                db.executemany("INSERT OR REPLACE INTO meta VALUES (?, ?)", self.meta.items())
        return db

    def remove(self) -> None:
        for suffix in ("", "-wal", "-shm"):
            Path(f"{self.path}{suffix}").unlink(missing_ok=True)


def has_renditions(db: sqlite3.Connection) -> bool:
    """False for an index from before it was recorded what each vector was made from, until its next build."""
    return any(name == "rendition" for _, name, *_ in db.execute("PRAGMA table_info(embeddings)"))


# rendition: what the vector was made from, thumb or preview. None: before that was recorded.
Embedded = namedtuple("Embedded", "image_key rendition")


def rows_of(db: sqlite3.Connection, table: str, columns: str, only: Set[str], where: str = "1") -> Iterator[tuple]:
    """The ID and these columns of every photo in the table that is `where`, or of those of them named in `only` if it
    names any."""
    if not only:
        return db.execute(f"SELECT source_id, asset_id, {columns} FROM {table} WHERE {where}")
    return db.execute(f"SELECT source_id, asset_id, {columns} FROM {table} WHERE source_id = ? "
                      f"AND asset_id IN (SELECT value FROM json_each(?)) AND {where}", (SOURCE, json.dumps([*only])))


def embedded_rows(db: sqlite3.Connection, only: Set[str] = frozenset()) -> dict[tuple[str, str], Embedded]:
    rendition = "rendition" if has_renditions(db) else "NULL"
    return {(source, asset): Embedded(*row) for source, asset, *row in
            rows_of(db, "embeddings", f"image_key, {rendition}", only)}


def embedded(row: Embedded | None, photo: Photo) -> bool:
    """It has a vector, and wasn't edited since."""
    return row is not None and row.image_key == photo.image_key


def sharper_image(cache: Path, photo: Photo, row: Embedded) -> str | None:
    """The thumbnail of a photo whose vector wasn't made from one: it shows more than a preview."""
    return None if row.rendition == "thumb" else cached_image(cache, photo.thumbs)


def needs_thumbnail(cache: Path, photo: Photo, row: Embedded | None) -> bool:
    """Indexed from a preview (or before renditions were recorded) and has no cached thumbnail now (#644)."""
    return embedded(row, photo) and row.rendition != "thumb" and cached_image(cache, photo.thumbs) is None


def count_needs_thumbnail(cache: Path, photos: list[Photo], known: dict[tuple[str, str], Embedded],
                          seen: dict[tuple[str, str], ReadRow], faces) -> int:
    """Photos needing a thumbnail for a sharper vector that aren't already waiting on a thumbnail for faces (#644)."""
    return sum(needs_thumbnail(cache, p, known.get(p.id))
               and (p.video or current(row := seen.get(p.id), faces, p) or bool(files_to_read(cache, p, row, True)))
               for p in photos)


ReadRow = namedtuple("ReadRow", "id state image_key rule model rendition medium_key bad_medium")


def ocr_rows(db: sqlite3.Connection, only: Set[str] = frozenset(), where: str = "1") -> dict[tuple[str, str], ReadRow]:
    return read_rows(db, "ocr", "rule", only, where)


def face_rows(db: sqlite3.Connection, only: Set[str] = frozenset()) -> dict[tuple[str, str], ReadRow]:
    return read_rows(db, "face_photos", "NULL", only)


def read_rows(db: sqlite3.Connection, table: str, rule: str, only: Set[str], where: str = "1") -> dict[tuple[str, str], ReadRow]:
    return {(source, asset): ReadRow(*row) for source, asset, *row in
            rows_of(db, table, f"id, state, image_key, {rule}, model, rendition, medium_key, bad_medium", only, where)}


def outdated(row: ReadRow, photo: Photo) -> bool:
    """The photo was edited since: what is known about its text or faces is about another picture."""
    return row.image_key != photo.image_key or bool(row.medium_key and row.medium_key not in photo.larger_keys)


def undecided(row: ReadRow | None, photo: Photo, rule: str) -> bool:
    """Whether to read it is still to be decided. Text once read stays, whatever a new rule would say. iCloud's
    word that it is a screenshot can come later."""
    return row is None or (row.state != "read" and row.rule != rule) or (row.state == "skipped" and photo.screenshot)


def other_unread(row: ReadRow, ocr) -> bool:
    """Not chosen for its text, which hasn't been read either, or by an older model."""
    return row.state == "skipped" and row.model != ocr.name


def improvable(row: ReadRow) -> bool:
    """Read from a thumbnail only, and a medium size may do better: none was tried in vain. (An
    original may have been: that says nothing about the medium.)"""
    return row.state == "read" and row.rendition == "thumb" \
        and all(bad.startswith("original:") for bad in (row.bad_medium or "").splitlines())


def has_ocr(db: sqlite3.Connection) -> bool:
    """False for an index from before #445, or whose build hasn't got to the text yet."""
    return db.execute("SELECT 1 FROM meta WHERE key = 'ocr'").fetchone() is not None


def has_faces(db: sqlite3.Connection) -> bool:
    """False for an index from before #446, or whose build hasn't got to the faces yet."""
    return db.execute("SELECT 1 FROM meta WHERE key = 'faces'").fetchone() is not None


# --- commands --------------------------------------------------------------------------------

def take_lock(data: Path, name: str = "index.lock", taken: str = "Another build is already running"):
    """Held until the returned file is closed or the process ends, however it ends."""
    lock = (data / name).open("w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        lock.close()
        raise IndexFailure("locked", taken) from None
    return lock


def building(data: Path) -> bool:
    """Whether a build has the index. Tried without waiting, and let go of at once."""
    try:
        with (data / "index.lock").open() as lock:
            fcntl.flock(lock, fcntl.LOCK_SH | fcntl.LOCK_NB)
    except FileNotFoundError:
        return False
    except BlockingIOError:
        return True
    return False


def build(args: argparse.Namespace, model, ocr, faces, argv: list[str], report: Callable[[dict], None]) -> None:
    if not (args.data_dir / "catalog.db").is_file():
        raise IndexFailure("catalog_unavailable", f"No catalog in {args.data_dir}")
    global gentle
    gentle = args.gentle
    if GPU_ENV_MARKER not in os.environ:  # a restart on the GPU runtime is already nice
        os.nice(10)  # the app comes first
    index, models = Index(args.data_dir / "index.db", model), args.data_dir / "models"
    with take_lock(args.data_dir), closing(index.open_for_build()) as db:
        # Before anything that can fail or take long: hidden and deleted photos leave the index, and
        # so do the text and faces of edited ones. With --photo only the photos named are read, here and in the index:
        # another one's rows would look like those of a deleted photo. The others that are gone leave in the next build
        # of all; until then a search doesn't find them either, as it goes by the catalog.
        since = db.execute("SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'newest'").fetchone() if args.photo else None
        photos, newest, later = live_photos_since(args.data_dir / "catalog.db", args.photo, since and since[0])
        use_gpu = not args.cpu and gpu_problem() is None

        def may_use_gpu() -> bool:
            """Asked when there is work for it: this may restart the build on the GPU runtime."""
            nonlocal use_gpu
            if use_gpu and model.gpu_runtime and GPU_ENV_MARKER not in os.environ:
                reason = restart_on_gpu_runtime(argv, report)
                report({"event": "warning", "code": "gpu_runtime", "message": f"{reason}, using the CPU"})
                use_gpu = False
            return use_gpu

        def others_left() -> bool:
            return not (args.photo or args.no_names) and next(texts_to_read(db, ocr, photos, args, False), None) is not None

        # Often they are all there is to do, in one build after another: a restart for them comes before what it would
        # repeat. Not a download, which can take long and be stopped: what is to leave the index leaves it first.
        if use_gpu and model.gpu_runtime and GPU_ENV_MARKER not in os.environ and others_left() and gpu_runtime_downloaded():
            become(argv, GPU_DEPENDENCIES)

        known = embedded_rows(db, args.photo)
        texts, seen = ocr_rows(db, args.photo), face_rows(db, args.photo)
        gone = (known.keys() | texts.keys() | seen.keys()) - {p.id for p in photos}

        def to_forget(rows: dict[tuple[str, str], ReadRow]) -> list[tuple[int]]:
            edited = {p.id for p in photos if (row := rows.get(p.id)) and outdated(row, p)}
            return [(row.id,) for photo_id, row in rows.items() if photo_id in gone or photo_id in edited]

        forget, forget_faces = to_forget(texts), to_forget(seen)
        with_faces = [row for row in forget_faces if db.execute("SELECT 1 FROM faces WHERE photo = ? LIMIT 1", row).fetchone()]
        with db:
            db.executemany("DELETE FROM embeddings WHERE source_id = ? AND asset_id = ?", gone)
            db.executemany("DELETE FROM ocr_text WHERE rowid = ?", forget)
            db.executemany("DELETE FROM ocr WHERE id = ?", forget)
            db.executemany("DELETE FROM faces WHERE photo = ?", forget_faces)
            db.executemany("DELETE FROM face_photos WHERE id = ?", forget_faces)
            forget_names(db, with_faces)
            # So that a search knows how many it lacks without counting: these, and those above newest. With --photo
            # those named and those that came since are looked at, and the others stay as they were counted.
            counted = {(source, asset) for source, asset, _ in rows_of(db, "lacking", "NULL", args.photo)}
            lacking = {p.id for p in photos if not embedded(known.get(p.id), p)}.union(later)
            fewer = db.executemany("DELETE FROM lacking WHERE source_id = ? AND asset_id = ?", counted - lacking).rowcount
            more = db.executemany("INSERT OR IGNORE INTO lacking VALUES (?, ?)", lacking - counted).rowcount
            if args.photo:  # neither is there until a build of all has counted
                db.execute("UPDATE meta SET value = value + ? WHERE key = 'lacking'", (more - fewer,))
                db.execute("UPDATE meta SET value = ? WHERE key = 'newest'", (newest,))
            else:
                db.executemany("INSERT OR REPLACE INTO meta VALUES (?, ?)", [("newest", str(newest)), ("lacking", str(len(lacking)))])
            del counted, lacking, later

        # With --photo the model isn't downloaded. Those named that aren't indexed yet are, with the model here: a
        # thumbnail downloaded for its faces is the first image of a photo synced without the window (#650).
        may_embed = not args.photo or model.downloaded(models)
        todo, again, named, skipped = [], [], [], 0
        # Those that may need a thumbnail once all is embedded: to look at every vector's row again takes long.
        unsharp = []
        for photo in photos:
            if embedded(row := known.get(photo.id), photo):
                if args.photo:
                    named.append(photo)
                if row.rendition != "thumb":
                    unsharp.append(photo)
                if may_embed and (path := sharper_image(args.cache_dir, photo, row)):
                    again.append((photo, "thumb", path))
            elif not may_embed:
                continue
            elif path := cached_image(args.cache_dir, photo.thumbs):
                todo.append((photo, "thumb", path))
            elif path := cached_image(args.cache_dir, photo.previews):
                todo.append((photo, "preview", path))
                unsharp.append(photo)
            else:
                skipped += 1
        del known, texts, seen

        if not args.photo and not model.downloaded(models):
            model.download(models, report)
        if not args.photo:
            for name in RETIRED_MODELS:
                shutil.rmtree(models / name, ignore_errors=True)
        done = embed_photos(db, model, models, todo, again, args, may_use_gpu, report)
        done |= {"removed": len(gone), "skipped_no_image": skipped, "pending": len(todo) - done["indexed"]}
        if not args.photo:
            choose_for_text(db, model, models, photos, args.photo)
        elif may_embed and has_ocr(db):  # else a build of all has yet to choose
            # Not only those embedded again just now: a run stopped after that left theirs undecided.
            choose_for_text(db, model, models, named + [photo for photo, *_ in todo], args.photo)
        text = read_text(db, ocr, photos, args, may_use_gpu, report, True)
        done["faces"] = read_faces(db, faces, models, photos, args, may_use_gpu, report)
        score_covers(db, model, photos, args.photo)
        ids = {photo.asset_id for photo in unsharp}
        done["needs_thumbnail"] = count_needs_thumbnail(args.cache_dir, unsharp, embedded_rows(db, ids), face_rows(db, ids),
                                                        faces) if ids else 0
        # The photos not chosen for their text are read last, as they are most of the photos and few hold any. Not in a build
        # of some photos, nor with --no-names, which says that more builds follow: a fetch waits for those to end. A
        # restart for those that came to it just now is due before the naming, or it would lose the summary of that.
        others = others_left()
        if others:
            may_use_gpu()
        # Not in a build of some photos: that comes again and again as larger images are fetched.
        done["names"] = None if args.photo or args.no_names else name_all_faces(db, faces, args, report)
        if others:
            # A GPU that failed in this build isn't tried again.
            failed = bool({done["provider"], text["provider"], done["faces"]["provider"]} - {None, "cuda"})
            others = read_text(db, ocr, photos, args, (lambda: False) if failed else may_use_gpu, report, False)
            for key in ("read", "failed", "later", "seconds"):
                text[key] += others[key]
            text["provider"] = others["provider"] or text["provider"]
        rows, more = ocr_rows(db, args.photo), bool(others and others["more"])
        left = text_known(rows, ocr, [photo for photo in photos if photo.id in rows], args.cache_dir, look=not more)
        done["text"] = {**text, **{key: left[key] for key in ("skipped", *WAITING, "others", "thumbnail_only")},
                        "seconds": round(text["seconds"], 1), "more": more}
        report({"event": "done", **done})


def name_now(args: argparse.Namespace, model, faces, report: Callable[[dict], None]) -> None:
    """Names the faces, if what they are named from changed: after builds of some photos (`build --photo`), which
    don't, as those come one after another while larger images are fetched."""
    os.nice(10)  # as a build: the app comes first
    index = Index(args.data_dir / "index.db", model)
    names = None
    if index.state() == "ok":
        with take_lock(args.data_dir), closing(index.open_for_build()) as db:
            if has_faces(db):
                names = name_all_faces(db, faces, args, report)
    report({"event": "done", "names": names})


def embed_photos(db: sqlite3.Connection, model, models: Path, new: list[tuple[Photo, str, str]],
                 again: list[tuple[Photo, str, str]], args: argparse.Namespace, may_use_gpu: Callable[[], bool],
                 report: Callable[[dict], None]) -> dict:
    """First the photos that aren't in the index as they are now, then those that have a better image now."""
    todo = [*(("indexed", *item) for item in new), *(("sharpened", *item) for item in again)][:args.limit]
    counts, provider, started = {"indexed": 0, "sharpened": 0, "failed": 0}, None, time.monotonic()
    if todo:
        session = Session(lambda gpu: model.image_embedder(models, gpu), may_use_gpu(), report)
        batch = args.batch or session.model.batch
        report({"event": "start", "stage": "images", "total": len(todo),
                "again": sum(kind == "sharpened" for kind, *_ in todo), "provider": session.provider})
        started = time.monotonic()
        for items in batched(decoded(session.model.load, todo, 2 * batch, session.provider), batch):
            readable = [(item, image) for item, image in items if image is not None]
            # As many at once as the model that runs takes: fewer on the CPU, also after the GPU failed.
            vectors = [vector for some in batched(readable, args.batch or session.model.batch)
                       for vector in session.run("embed", [image for _, image in some])]
            with db:
                # In place: a REPLACE moves the row to the end, and leaves half-empty pages where it was.
                db.executemany("INSERT INTO embeddings (source_id, asset_id, image_key, vector, rendition) "
                               "VALUES (?, ?, ?, ?, ?) ON CONFLICT (source_id, asset_id) DO UPDATE SET "
                               "image_key = excluded.image_key, vector = excluded.vector, rendition = excluded.rendition",
                               [(*photo.id, photo.image_key, vector, rendition)
                                for ((_, photo, rendition, _), _), vector in zip(readable, vectors)])
                db.executemany("UPDATE face_photos SET look = NULL WHERE source_id = ? AND asset_id = ?",
                               [photo.id for (_, photo, *_), _ in readable])
                # Skipped because of what the preview showed: choose_for_text decides again, by the new vector. What
                # was read in one meanwhile stays.
                sharpened = [photo.id for (kind, photo, *_), _ in readable if kind == "sharpened"]
                db.executemany("DELETE FROM ocr WHERE source_id = ? AND asset_id = ? AND state = 'skipped' "
                               "AND rendition IS NULL", sharpened)
                db.executemany("UPDATE ocr SET rule = '' WHERE source_id = ? AND asset_id = ? AND state = 'skipped'", sharpened)
                counted = db.executemany("DELETE FROM lacking WHERE source_id = ? AND asset_id = ?",
                                         [photo.id for (_, photo, *_), _ in readable]).rowcount
                db.execute("UPDATE meta SET value = value - ? WHERE key = 'lacking'", (counted,))
            for (kind, *_), _ in readable:
                counts[kind] += 1
            counts["failed"] += len(items) - len(readable)
            provider = session.provider
            report(progress("images", sum(counts.values()), len(todo), started, provider))
    return {**counts, "provider": provider, "seconds": round(time.monotonic() - started, 1)}


def progress(stage: str, done: int, total: int, started: float, provider: str) -> dict:
    return {"event": "progress", "stage": stage, "done": done, "total": total,
            "rate": round(done / (time.monotonic() - started), 1), "provider": provider}


def decoded(load: Callable, items: Iterable[tuple], ahead: int, provider: str) -> Iterator[tuple[tuple, object]]:
    """Each item with what `load` makes of its last element, None when that fails.

    `ahead` images are decoded while the caller works; no more than that are in memory. On battery also one at a time,
    but a GPU (`provider`) never waits for that."""
    def attempt(source):
        try:
            return load(source)
        except Exception:  # Pillow raises many types for a damaged file
            return None

    with ThreadPoolExecutor(1 if gentle and provider == "cpu" else min(8, os.cpu_count() or 1)) as pool:
        items = iter(items)
        loading = deque((item, pool.submit(attempt, item[-1])) for item in islice(items, ahead))
        while loading:
            item, image = loading.popleft()
            loading.extend((item, pool.submit(attempt, item[-1])) for item in islice(items, 1))
            yield item, image.result()


# How long a build reads photos that weren't chosen for their text: on a slow computer all of them take hours, and what
# is downloaded or new by then goes first, in the builds that follow.
OTHERS_SECONDS = 120


def since_boot() -> float:
    """Seconds, with those the computer slept: after that a build isn't to go on for as long as it still had."""
    return time.clock_gettime(time.CLOCK_BOOTTIME)


def others_to_read(db: sqlite3.Connection, ocr, photos: list[Photo]) -> Iterator[tuple[Photo, ReadRow]]:
    """The photos not chosen for their text in which it is still to be read, if the images that the catalog says are
    here can be. A thousand at a time: they are most of the photos, and a build gets through a few hundred."""
    for some in batched(photos, 1000):
        rows = ocr_rows(db, {photo.asset_id for photo in some}, "state = 'skipped'")
        for photo in some:
            row = rows.get(photo.id)
            if row and other_unread(row, ocr) and (photo.thumbs or photo.larger):
                yield photo, row


def texts_to_read(db: sqlite3.Connection, ocr, photos: list[Photo], args: argparse.Namespace,
                  chosen: bool) -> Iterator[tuple[ReadRow, list[ImageFile]]]:
    """Of the photos chosen for their text, or of the others: those to read now, and from what."""
    if chosen:
        rows = ocr_rows(db, args.photo, "state <> 'skipped'")
        to_read = ((photo, row, unread(row, ocr)) for photo in photos if (row := rows.get(photo.id)))
    else:
        to_read = ((photo, row, True) for photo, row in others_to_read(db, ocr, photos))
    for photo, row, again in to_read:
        if files := files_to_read(args.cache_dir, photo, row, again):
            yield row, files


def read_text(db: sqlite3.Connection, ocr, photos: list[Photo], args: argparse.Namespace,
              may_use_gpu: Callable[[], bool], report: Callable[[dict], None], chosen: bool) -> dict:
    """Reads the photos chosen for their text, also again from a better image; or the others, each once, for
    OTHERS_SECONDS. `more`: that time was over before all were, and another build gets further."""
    todo, again = islice(texts_to_read(db, ocr, photos, args, chosen), args.limit), 0
    if chosen:
        todo = list(todo)
        total, again = len(todo), sum(not unread(row, ocr) for row, _ in todo)
    else:  # at most: their files are looked for only as each comes up
        total = sum(1 for _ in islice(others_to_read(db, ocr, photos), args.limit))
    counts, provider, started, settled, more = Counter(), None, time.monotonic(), 0, False
    if total:
        session = Session(ocr.reader, may_use_gpu(), report)
        report({"event": "start", "stage": "text", "total": total, "again": again, "provider": session.provider})
        started, until = time.monotonic(), since_boot() + OTHERS_SECONDS
        # Decoding is much quicker than reading, so two at hand are enough.
        for (row, files), (file, image, bad, damaged) in decoded(partial(first_readable, session.model.load), todo, 2, session.provider):
            if not chosen and counts and since_boot() >= until:
                more = settled > 0
                break
            lines = None
            if file:
                with suppress(ReadFailed):  # left as it is, for the next build
                    lines = session.run("read", image)
            with db:
                if bad:
                    db.execute("UPDATE ocr SET bad_medium = ? WHERE id = ?", ("\n".join(filter(None, [row.bad_medium, *bad])), row.id))
                if lines is not None:
                    db.execute("UPDATE ocr SET state = ?, model = ?, rendition = ?, medium_key = ?, width = ?, "
                               "height = ? WHERE id = ?", ("read" if chosen else "skipped", ocr.name, file.rendition, file.key,
                                                           *session.model.size(image), row.id))
                    db.execute("DELETE FROM ocr_text WHERE rowid = ?", (row.id,))
                    db.execute("INSERT INTO ocr_text (rowid, text) VALUES (?, ?)", (row.id, "\n".join(lines)))
                elif damaged and row.state == "waiting":
                    db.execute("UPDATE ocr SET state = 'failed' WHERE id = ?", (row.id,))
                elif damaged and not chosen and files[-1].rendition == "thumb":  # else its thumbnail is still to come
                    db.execute("UPDATE ocr SET model = ? WHERE id = ?", (ocr.name, row.id))
            counts["failed" if lines is None else "read"] += 1
            settled += damaged or lines is not None  # not tried again, or not from these files
            provider = session.provider
            report(progress("text", counts.total(), total, started, provider))
    if counts.total() < total:  # whoever counts on from here, in the next build, goes by the last one
        report({**progress("text", counts.total(), total, started, provider or session.provider), "last": True})
    return {"read": counts["read"], "failed": counts["failed"], "later": counts.total() - settled, "provider": provider,
            "seconds": time.monotonic() - started, "more": more}


# Photos not looked at yet; those of them that need something larger than the preview they have (of text: only those
# chosen for it); and, not among those waiting, the ones without any image.
WAITING = ("waiting", "needs_larger", "no_image")
FACES_WAITING = WAITING[:2]  # a thumbnail can always be downloaded for a photo (#650)


def count_waiting(counts: Counter, cache: Path, photo: Photo, row: ReadRow | None) -> None:
    if files_to_read(cache, photo, row, True):
        counts["waiting"] += 1
    elif cached_image(cache, photo.previews):
        counts["waiting"] += 1
        counts["needs_larger"] += 1
    else:
        counts["no_image"] += 1


def unread(row: ReadRow, ocr) -> bool:
    """Chosen for its text, which hasn't been read, or by an older model."""
    return row.state == "waiting" or (row.state == "read" and row.model != ocr.name)


def text_known(rows: dict[tuple[str, str], ReadRow], ocr, photos: list[Photo], cache: Path, rule: str | None = None,
               look: bool = True) -> Counter:
    """How many photos are read, skipped, failed or waiting. With a rule, those to be chosen by it wait too. Skipped
    are those not chosen whose thumbnail isn't here: they are read when it is, but it isn't worth a download. Others: of
    those waiting, the ones not chosen: without `look` by what the catalog says is here, as a build counts them that
    others follow, since they can be most of the library."""
    counts = Counter()
    for photo in photos:
        row = rows.get(photo.id)
        if row and row.state == "skipped" and outdated(row, photo):
            row = None  # the next build decides anew
        if row is None or (rule and undecided(row, photo, rule)):
            if cached_image(cache, photo.thumbs + photo.previews) or larger_images(cache, photo):
                counts["waiting"] += 1  # it may hold none, so nothing larger is needed yet
                continue
            if row is None:  # with no image to go by, a build chooses only a screenshot
                counts["no_image"] += photo.screenshot
                continue
        if outdated(row, photo) or unread(row, ocr):
            count_waiting(counts, cache, photo, row)
        elif other_unread(row, ocr):
            here = bool(files_to_read(cache, photo, row, True) if look else photo.thumbs or photo.larger)
            counts["waiting" if here else "skipped"] += 1
            counts["others"] += here
        elif row.state == "skipped":
            counts["read" if row.rendition else "failed"] += 1
        else:
            counts[row.state] += 1
            if improvable(row):
                counts["thumbnail_only"] += 1
                counts["larger_here"] += bool(files_to_read(cache, photo, row, False))
    return counts


def files_to_read(cache: Path, photo: Photo, row: ReadRow | None, again: bool) -> list[ImageFile]:
    """What to try for its text or faces, best first; without `again`, only what is better than what was read."""
    bad = (row and row.bad_medium or "").split("\n")
    # Of the kind it was read from, only a file that comes before that one is better, also when that one has
    # left the cache since. An original is as good as a medium.
    better = photo.larger_keys
    if not again and row.medium_key in better:
        better = better[:better.index(row.medium_key)]
    files = [file for file in larger_images(cache, photo)
             if (again or row.rendition in (None, "thumb") or (row.rendition == file.rendition and file.key in better))
             and (fingerprint := file.fingerprint()) and fingerprint not in bad]
    if again and (path := cached_image(cache, photo.thumbs)):  # a preview is too small
        files.append(ImageFile("thumb", None, path))
    return files


def passing(error: Exception) -> bool:
    """Whether reading the same file may work another time: it isn't the file that is damaged."""
    return isinstance(error, (ReadFailed, MemoryError)) or bool(getattr(error, "errno", None))


def first_readable(load: Callable, files: list[ImageFile]) -> tuple[ImageFile | None, object, list[str], bool]:
    """The first file that can be decoded and its image, the fingerprints of larger ones that can't,
    and whether every file is damaged."""
    bad, damaged = [], True
    for file in files:
        try:
            return file, load(file.path), bad, False
        except FileNotFoundError:  # it left the cache just now: as if it had never been there
            damaged = False
        except Exception as error:
            if passing(error):
                return None, None, bad, False
            if file.rendition != "thumb" and (fingerprint := file.fingerprint()):
                bad.append(fingerprint)
    return None, None, bad, damaged


def text_rule(model) -> str:
    """Changes with anything that decides which photos are chosen, so that all those that weren't are looked at again."""
    rule = json.dumps([model.name, model.revision, model.text_prompts, model.text_threshold])
    return hashlib.sha256(rule.encode()).hexdigest()[:12]


def choose_for_text(db: sqlite3.Connection, model, models: Path, photos: list[Photo], only: Set[str]) -> None:
    """Decide for each photo not decided on by this rule whether its text is worth a larger image: skipped, or waiting.
    What was read in it stays either way, until it is read again. One read from a larger image while it was skipped is
    read: its thumbnail may be all that is left here, and shows less. (By an older model: unread, as any other.)"""
    rule, rows, prompts = text_rule(model), ocr_rows(db, only), None
    new = [p for p in photos if undecided(rows.get(p.id), p, rule)]
    for chunk in batched(new, 1000):
        vectors = {}
        for photo in chunk:
            if row := db.execute("SELECT vector FROM embeddings WHERE source_id = ? AND asset_id = ? AND image_key = ?",
                                 (*photo.id, photo.image_key)).fetchone():
                vectors[photo.id] = row[0]
        if vectors and prompts is None:
            prompts = model.text_embedder(models).embed(model.text_prompts)
        scores = {}
        if vectors:
            scores = dict(zip(vectors, map(max, zip(*(similarities(p, [*vectors.values()]) for p in prompts)))))
        with db:
            for photo in chunk:
                old = rows.get(photo.id)
                if photo.screenshot or scores.get(photo.id, -1) >= model.text_threshold:
                    state = old.state if old and old.state != "skipped" else "waiting"
                    if old and old.state == "skipped" and old.rendition in ("medium", "original"):
                        state = "read"
                    if old and old.state == "skipped":  # now it counts as text in its cover score
                        db.execute("UPDATE face_photos SET look = NULL WHERE source_id = ? AND asset_id = ?", photo.id)
                elif photo.id in scores:
                    state = "skipped"
                else:
                    continue  # not indexed yet, so there is nothing to go by
                db.execute("INSERT INTO ocr (source_id, asset_id, state, image_key, rule) VALUES (?, ?, ?, ?, ?) "
                           "ON CONFLICT (source_id, asset_id) DO UPDATE SET state = excluded.state, "
                           "rule = excluded.rule", (*photo.id, state, photo.image_key, rule))
    with db:
        db.execute("INSERT OR IGNORE INTO meta VALUES ('ocr', '1')")  # from here on, no match means no match


def read_faces(db: sqlite3.Connection, faces, models: Path, photos: list[Photo], args: argparse.Namespace,
               may_use_gpu: Callable[[], bool], report: Callable[[dict], None]) -> dict:
    if not faces.downloaded(models):
        faces.download(models, report)
    rows, photos = face_rows(db, args.photo), [photo for photo in photos if not photo.video]
    todo = []
    for photo in photos:
        row = rows.get(photo.id)
        if files := files_to_read(args.cache_dir, photo, row, row is None or row.model != faces.name):
            todo.append((photo, row, files))
    todo = todo[:args.limit]
    known, new = crops_known(db, faces, args)
    with db:
        db.executemany("DELETE FROM face_crops WHERE crop_id = ?",
                       [row for row in db.execute("SELECT crop_id FROM face_crops").fetchall() if row[0] not in known])
        db.execute("INSERT OR IGNORE INTO meta VALUES ('faces', '1')")  # from here on, no match means no match

    counts, provider, started = Counter(), None, time.monotonic()
    if todo or new:
        # A few crops alone are quicker on the CPU than CUDA is to start.
        session = Session(partial(faces.reader, models), bool(todo) and may_use_gpu(), report)
        for crop, file, vector in embed_crops(session, args.cache_dir, new):
            with db:
                db.execute("INSERT OR REPLACE INTO face_crops VALUES (?, ?, ?, ?)", (crop, file, faces.name, vector))
    if todo:
        again = sum(row is not None and row.model == faces.name for _, row, _ in todo)
        report({"event": "start", "stage": "faces", "total": len(todo), "again": again, "provider": session.provider})
        started = time.monotonic()
        for (photo, row, _), (file, image, bad, damaged) in decoded(partial(first_readable, session.model.load), todo, 8, session.provider):
            found = None
            if file:
                with suppress(ReadFailed):  # left as it is, for the next build
                    found = session.run("read", image)
            bad = "\n".join(filter(None, [row and row.bad_medium, *bad])) or None
            with db:
                if found is not None or (damaged and (row is None or row.model != faces.name)):
                    size = session.model.size(image) if found is not None else (None, None)
                    [photo_id] = db.execute(
                        "INSERT INTO face_photos (source_id, asset_id, state, image_key, model, rendition, medium_key, width, "
                        "height, bad_medium) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?) ON CONFLICT (source_id, asset_id) DO UPDATE SET "
                        "state = excluded.state, model = excluded.model, rendition = excluded.rendition, "
                        "medium_key = excluded.medium_key, width = excluded.width, height = excluded.height, "
                        "bad_medium = excluded.bad_medium, look = NULL RETURNING id",
                        (*photo.id, "failed" if found is None else "read", photo.image_key, faces.name,
                         file and file.rendition, file and file.key, *size, bad)).fetchone()
                    rows = [(photo_id, n, *face) for n, face in enumerate(found or ())]
                    before = db.execute("SELECT * FROM faces WHERE photo = ? ORDER BY n", (photo_id,)).fetchall()
                    if before != rows:  # found, gone or moved: the names of the faces were of others
                        db.execute("DELETE FROM faces WHERE photo = ?", (photo_id,))
                        db.executemany("INSERT INTO faces VALUES (?, ?, ?, ?, ?, ?, ?, ?)", rows)
                        forget_names(db, [(photo_id,)])
                elif row and bad:
                    db.execute("UPDATE face_photos SET bad_medium = ? WHERE id = ?", (bad, row.id))
            counts["failed" if found is None else "read"] += 1
            counts["later"] += found is None and not damaged
            counts["found"] += len(found or ())
            provider = session.provider
            report(progress("faces", counts["read"] + counts["failed"], len(todo), started, provider))
    left = faces_known(face_rows(db, args.photo) if todo else rows, faces, photos, args.cache_dir)
    return {"read": counts["read"], "failed": counts["failed"], "later": counts["later"], "found": counts["found"],
            **{key: left[key] for key in FACES_WAITING}, "provider": provider,
            "seconds": round(time.monotonic() - started, 1)}


def cover_rule(model) -> str:
    """Changes with anything a cover score depends on, so that all photos are scored again."""
    rule = json.dumps([model.name, model.revision, model.cover_directions, model.cover_look, model.cover_place,
                       model.cover_undressed, LOOK_POINTS, PLACE_POINTS, PLACE_MOST, TEXT_PENALTY, UNDRESSED_PENALTY,
                       FOCUS_FACE, text_rule(model)])
    return hashlib.sha256(rule.encode()).hexdigest()[:12]


def covers_due(db: sqlite3.Connection, model) -> bool:
    """The next build of all scores every cover: none were yet, or by another rule."""
    return (bool(getattr(model, "cover_directions", ()))
            and db.execute("SELECT value FROM meta WHERE key = 'covers'").fetchone() != (cover_rule(model),))


# The photos that can be scored and aren't: with a vector of their picture now, and looked at for text.
UNSCORED = ("face_photos p "
            "CROSS JOIN embeddings e ON e.source_id = p.source_id AND e.asset_id = p.asset_id AND e.image_key = p.image_key "
            "CROSS JOIN ocr o ON o.source_id = p.source_id AND o.asset_id = p.asset_id WHERE p.look IS NULL")


def covers_missing(db: sqlite3.Connection, model) -> bool:
    """A build of all has covers to score: by the rule now, or those that a stopped build left."""
    return covers_due(db, model) or (bool(getattr(model, "cover_directions", ())) and has_ocr(db)
                                     and db.execute(f"SELECT 1 FROM {UNSCORED} LIMIT 1").fetchone() is not None)


def focus(boxes: list[tuple[int, int, int, int]], width: int, height: int) -> tuple[int | None, int | None]:
    """The centre of the box around the main faces, each (x, y, width, height), in percent of the picture."""
    if not boxes:
        return None, None
    least = FOCUS_FACE * max(box[3] for box in boxes)
    main = [box for box in boxes if box[3] >= least]
    x, y = (min(100, max(0, round(50 * (min(b[i] for b in main) + max(b[i] + b[i + 2] for b in main)) / size)))
            for i, size in enumerate((width, height)))
    return x, y


def score_covers(db: sqlite3.Connection, model, photos: list[Photo], only: Set[str]) -> None:
    """Scores as covers the photos not scored yet that have a vector and were looked at for text and faces. It
    takes what is in the index: no model is loaded."""
    directions = getattr(model, "cover_directions", ())
    if not directions:
        return
    due = covers_due(db, model)
    if due:
        if only:  # the next build of all scores them all again
            return
        with db:
            db.execute("UPDATE face_photos SET look = NULL")

    import numpy as np

    unit = np.stack([np.frombuffer(b85decode(d), np.int8) for d in directions]).astype(np.float32)
    unit /= np.linalg.norm(unit, axis=1, keepdims=True)
    screenshots = {p.id for p in photos if p.screenshot}
    # As rows_of: those named are looked up, so that a batch costs the same in any library.
    listed, named = ("json_each(:only) n CROSS JOIN ", " AND p.source_id = :source AND p.asset_id = n.value") if only else ("", "")
    sql = (f"SELECT p.id, p.source_id, p.asset_id, p.width, p.height, o.state, e.vector FROM {listed}{UNSCORED} "
           f"AND p.id > :after{named} ORDER BY p.id LIMIT {COVER_CHUNK}")
    values = {"only": json.dumps([*only]), "source": SOURCE, "after": 0}
    while rows := db.execute(sql, values).fetchall():
        ids, sources, assets, widths, heights, states, vectors = zip(*rows)
        values["after"] = ids[-1]
        likeness = np.frombuffer(b"".join(vectors), "<f2").reshape(len(rows), -1).astype(np.float32) @ unit.T
        penalty = np.array([TEXT_PENALTY * (state != "skipped" or (source, asset) in screenshots)
                            for source, asset, state in zip(sources, assets, states)])
        penalty += UNDRESSED_PENALTY * (likeness[:, 4] > model.cover_undressed)
        mean, deviation = model.cover_look
        look = np.rint(LOOK_POINTS * (likeness[:, 0] - mean) / deviation).astype(int) - penalty
        mean, deviation = model.cover_place
        place = np.clip(np.rint(PLACE_POINTS * (likeness[:, 1:4].max(axis=1) - mean) / deviation),
                        -PLACE_MOST, PLACE_MOST).astype(int)
        boxes = {}
        for photo, *box in db.execute("SELECT photo, x, y, width, height FROM faces "
                                      "WHERE photo IN (SELECT value FROM json_each(?))", (json.dumps(ids),)):
            boxes.setdefault(photo, []).append(box)
        with db:
            db.executemany("UPDATE face_photos SET look = ?, place = ?, focus_x = ?, focus_y = ? WHERE id = ?",
                           [(a, b, *focus(boxes.get(row, []), width, height), row)
                            for row, a, b, width, height in zip(ids, look.tolist(), place.tolist(), widths, heights)])
    if due:  # only now: a build that was stopped leaves them due, so that another one is started for them
        with db:
            db.execute("INSERT OR REPLACE INTO meta VALUES ('covers', ?)", (cover_rule(model),))


def current(row: ReadRow | None, faces, photo: Photo) -> bool:
    """What is known about its faces is about the photo as it is, and from this model."""
    return row is not None and row.model == faces.name and not outdated(row, photo)


def faces_known(rows: dict[tuple[str, str], ReadRow], faces, photos: list[Photo], cache: Path) -> Counter:
    """How many photos are read, failed or waiting. One with only a preview or no image at all needs a thumbnail
    (#650: a sync without the window brings none), and none has no image for good."""
    counts = Counter()
    for photo in photos:
        if photo.video:
            continue
        row = rows.get(photo.id)
        if current(row, faces, photo):
            counts[row.state] += 1
        else:
            counts["waiting"] += 1
            counts["needs_larger"] += not files_to_read(cache, photo, row, True)
    return counts


def crops_known(db: sqlite3.Connection | None, faces, args: argparse.Namespace) -> tuple[set[str], list[str]]:
    """The reference pictures that are in the index as they are in the cache now, or no longer in the cache (the
    app goes by the same rule: IndexReader::readPeople), and those still to be looked at."""
    known, new = set(), []
    for crop in reference_crops(args.data_dir / "catalog.db"):
        row = db and db.execute("SELECT file FROM face_crops WHERE crop_id = ? AND model = ?", (crop, faces.name)).fetchone()
        now = crop_file(args.cache_dir, crop).fingerprint()
        if row and now in (row[0], None):
            known.add(crop)
        elif now:
            new.append(crop)
    return known, new


def embed_crops(session: Session, cache: Path, crops: list[str]) -> Iterator[tuple[str, str, bytes | None]]:
    """Each crop with its file's fingerprint and the vector of its largest face, None without one. Leaves out
    those that can't be read just now."""
    for crop in crops:
        file = crop_file(cache, crop)
        if not (fingerprint := file.fingerprint()):
            continue
        try:
            found = session.run("read", session.model.load(file.path))
        except Exception as error:
            if passing(error):
                continue
            found = []
        yield crop, fingerprint, found[0].vector if found else None


# --- who each face is (#679) -------------------------------------------------------------------
#
# Every face is linked to the faces most like it among those of photos taken near its date, never of its own photo.
# Names start at the faces somebody confirmed in Apple Photos and at the faces most like iCloud's reference pictures,
# and spread along strong links (label propagation). A face takes a name that holds at least half of what reaches it;
# one no name reaches goes to whoever's reference picture it is most like, if that is FACE_THRESHOLD or more. Last, a
# person is in a photo once. Measured on faces confirmed by hand: wrong names 24% -> 2%. Windows of 3 to 12 months
# gave the same within a point or two; links weaker than 0.65 let one sibling be named twice in a photo.

NAMING = "names-5"  # change it with anything that changes who a face is, or how sure
NAME_WINDOW = 0.5   # years
NAME_LINKS = 10     # links a face keeps, the strongest
NAME_STRONG = 0.65  # the least likeness of a link
NAME_SEEDS = 5      # a reference picture names the faces most like it, at most so many,
NAME_SEED_LEAST = 0.6  # and only as alike as this
NAME_KEEP = 0.9     # how much of a name goes on along a link each round
NAME_ROUNDS = 40
NAME_SHARE = 0.5
NAME_LEAST_MASS = 1e-4
FACE_THRESHOLD = 0.46  # the app's (kFaceModel in src/indexreader.cpp)
NEAR_LABEL = 0.08   # a confirmed face is the index's face nearest it, if its centre is this near, a share of the picture
# What a step holds is bounded by these, however many faces and people there are: faces compared with their window
# at a time; numbers (floats) in a piece of faces by people, or of links by people; and in the names spreading, for
# as many people at a time as fit. A child can have thousands of faces in half a year, all alike: keeping every pair
# above a likeness ran a machine out of memory, and so would a matrix of every face by every person named.
LINK_ROWS, LINK_COLUMNS = 512, 8192
# The most a float32 product of two such vectors of up to 512 numbers can be off (512 * 2 ** -24, twice), which
# few_strongest works out again those within.
LINK_ERROR = 2.0 ** -14
# Numbers (pairs by dimensions) few_strongest works out exactly at a time: faces all a float16 step apart from each
# other put every pair of a piece within that error.
LINK_EXACT = 1 << 21
LINK_GAINS = 1 << 20  # new faces' links into kept lists held before they are merged (more, once they are more)
NAME_PIECE = 8 << 20
NAME_STATE = 16 << 20


def face_links(vec, year, photo, step=lambda: None, links=None):
    """Undirected links (lo, hi, likeness): each dated face with the NAME_LINKS faces most like it among those of
    photos within NAME_WINDOW years, never of its own photo, NAME_STRONG or more. `step` is called after each piece
    of rows (Links.steps of them). `links`: a Links that knows those of the last naming; without one, all are worked
    out."""
    import numpy as np

    i, j, w = (links or Links(vec, year, photo)).lists(step)
    lo, hi = np.minimum(i, j), np.maximum(i, j)
    _, first = np.unique(lo * len(vec) + hi, return_index=True)  # one found from both ends is one link
    return lo[first], hi[first], w[first]


class Links:
    """The NAME_LINKS strongest links of each dated face, worked out again only where they may have changed since the
    last naming (`before`, as stored_links read it): for faces that are new or whose photo was re-dated, or whose
    vector differs (read again, or of another model), and for faces that had a link to any of those, or to a face
    that is gone. The others keep theirs and take the new faces that are stronger than their tenth. Without `before`,
    every face's are worked out: the same lists either way, to the last bit (few_strongest), ties going to the face
    first in time (as `order`). `photo` and `number` are sorted, as name_all_faces reads them; they and `sig` (its
    fingerprints) are needed with `before`. With `keep`, `found` holds each face's links once worked out, to store."""

    def __init__(self, vec, year, photo, number=None, sig=None, before=None, keep=False):
        import numpy as np

        self.vec, n = vec, len(vec)
        dated = ~np.isnan(year)
        self.order = order = np.flatnonzero(dated)[np.argsort(year[dated], kind="stable")]
        self.rank = rank = np.full(n, -1, np.int64)
        rank[order] = np.arange(len(order))
        self.years, self.photos = year[order].astype(np.float32), photo[order]
        self.floor = None  # by place in `order`: how alike a new face must be to join a kept list; inf for no list
        self.kept = None   # (face, face, likeness): the lists kept as they were
        redo = dated
        if before is not None and n:
            stored, edges = before["photo"], before["src"]
            at = np.minimum(np.searchsorted(photo, stored) + before["n"], n - 1)
            same = (photo[at] == stored) & (number[at] == before["n"]) & (year[at] == before["year"]) & \
                (sig[at] == before["sig"]).all(1)
            lost = np.zeros(len(stored), bool)
            lost[edges[~same[before["dst"]]]] = True  # a face of a link is gone, or changed
            kept_as_was = same & ~lost
            new = dated.copy()
            new[at[same]] = False
            redo = new.copy()
            redo[at[same & lost]] = True
            kept = kept_as_was[edges]
            self.kept = at[edges[kept]], at[before["dst"][kept]], before["likeness"][kept]
            floor = np.full(len(stored), np.inf, np.float32)  # the tenth of a full list; NAME_STRONG for a shorter one
            np.minimum.at(floor, edges[kept], before["likeness"][kept])
            floor[np.bincount(edges[kept], minlength=len(stored)) < NAME_LINKS] = NAME_STRONG
            self.floor = np.full(len(order), np.inf, np.float32)
            self.floor[rank[at[kept_as_was]]] = floor[kept_as_was]
            self.new = new[order]
        self.rows = np.sort(rank[np.flatnonzero(redo)])  # places in `order` whose lists are worked out
        # Pieces of at most LINK_ROWS of them, within NAME_WINDOW of each other: few rows far apart don't make a piece
        # compare with all the years between them.
        self.pieces = []
        years, a = self.years[self.rows], 0
        while a < len(years):
            b = min(a + LINK_ROWS, int(np.searchsorted(years, years[a] + NAME_WINDOW, side="right")))
            self.pieces.append((a, b))
            a = b
        self.steps = len(self.pieces)
        self.keep, self.found = keep, None

    def lists(self, step=lambda: None):
        """Each dated face's links (face, face, likeness), by face's place in `order`, the strongest first."""
        import numpy as np

        vec, order, years, photos, floor = self.vec, self.order, self.years, self.photos, self.floor
        found, gained = [], (np.zeros(0, np.int64), np.zeros(0, np.int64), np.zeros(0, np.float32))
        # New faces' gains not yet merged into `gained`: merged once they outnumber it (or LINK_GAINS), so each gain is
        # sorted a few times in all, not with every piece of columns. Pieces without a new face, or columns without a
        # kept list, have none.
        pending, held = [], 0
        kept = floor is not None and bool(np.isfinite(floor).any())
        for a, b in self.pieces:
            places = self.rows[a:b]
            joining = kept and bool(self.new[places].any())
            first, last = years[places[0]], years[places[-1]]
            lo = int(np.searchsorted(years, first - NAME_WINDOW))
            hi = int(np.searchsorted(years, last + NAME_WINDOW, side="right"))
            rows = vec[order[places]]
            # The strongest of each so far: which of the rows, which face (as a place in `order`), how alike.
            row, at, like = np.zeros(0, np.int64), np.zeros(0, np.int64), np.zeros(0, np.float32)
            for c in range(lo, hi, LINK_COLUMNS):
                d = min(c + LINK_COLUMNS, hi)
                alike = link_piece(rows, vec[order[c:d]])
                # Too far apart: with the years in order, only faces at the ends of the window can be, and only for some rows.
                ends = np.flatnonzero((years[c:d] < last - NAME_WINDOW) | (years[c:d] > first + NAME_WINDOW))
                alike[:, ends] = np.where(np.abs(years[places, None] - years[c + ends]) > NAME_WINDOW, -1, alike[:, ends])
                alike[photos[places, None] == photos[None, c:d]] = -1
                columns = vec[order[c:d]]
                # The strongest of these, then of those and the strongest before.
                r, q, w = few_strongest(alike, NAME_STRONG, rows, columns)
                row, at, like = strongest(np.concatenate([row, r]), np.concatenate([at, q + c]), np.concatenate([like, w]))
                if joining and np.isfinite(floor[c:d]).any():  # what the new faces among the rows add to kept lists
                    joins = np.where(self.new[places, None], alike, -1).T
                    q, r, w = few_strongest(joins, floor[c:d], columns, rows)
                    pending.append((q + c, places[r], w))
                    held += len(q)
                    if held > max(len(gained[0]), LINK_GAINS):
                        gained = strongest(*(np.concatenate([was, *now]) for was, now in zip(gained, zip(*pending))))
                        pending, held = [], 0
            found.append((places[row], at, like))
            step()
        if pending:
            gained = strongest(*(np.concatenate([was, *now]) for was, now in zip(gained, zip(*pending))))
        empty = np.zeros(0, np.int64), np.zeros(0, np.int64), np.zeros(0, np.float32)
        i, j, w = (np.concatenate(part) for part in zip(*found)) if found else empty
        if self.kept is not None:
            ki, kj, kw = self.rank[self.kept[0]], self.rank[self.kept[1]], self.kept[2]
            joined = np.isin(ki, gained[0])  # lists with a new face in them: the strongest of both
            mi, mj, mw = strongest(np.concatenate([ki[joined], gained[0]]), np.concatenate([kj[joined], gained[1]]),
                                   np.concatenate([kw[joined], gained[2]]))
            i, j, w = (np.concatenate(part) for part in ((i, ki[~joined], mi), (j, kj[~joined], mj), (w, kw[~joined], mw)))
        by = np.lexsort((j, -w, i))  # by face's place, the strongest first, as of one piece after another
        i, j, w = order[i[by]], order[j[by]], w[by]
        # Only once: what it worked from is no longer needed while the names spread.
        self.vec = self.order = self.rank = self.years = self.photos = self.floor = self.kept = self.new = self.rows = None
        if self.keep:
            self.found = i.astype(np.int32), j.astype(np.int32), w
        return i, j, w


def few_strongest(alike, least, mine, others):
    """(row, column, likeness) of the NAME_LINKS strongest of each row of `alike` (the float32 product of the vectors
    `mine` and `others`), `least` or more (a number, or one a row); of equals, the first column. The rounding of that
    product depends on the size of the piece, so those within its error of the tenth, or of `least`, are worked out
    again exactly and chosen by that: the links are the same whatever the pieces, and however they were found before.
    Of copies of a face, all as alike, only the first NAME_LINKS can be among them."""
    import numpy as np

    few = min(NAME_LINKS, alike.shape[1])
    if not few:
        return np.zeros(0, np.int64), np.zeros(0, np.int64), np.zeros(0, np.float32)
    least = np.broadcast_to(np.asarray(least, np.float32).reshape(-1, 1), (alike.shape[0], 1))
    tenth = np.partition(alike, -few, axis=1)[:, -few, None]
    r, q = np.divmod(np.flatnonzero(alike >= np.maximum(tenth, least) - LINK_ERROR), alike.shape[1])
    if len(r) > NAME_LINKS * alike.shape[0]:  # copies: of each row, the first NAME_LINKS of the same vector
        seen = np.unique(q)
        _, copy = np.unique(np.ascontiguousarray(others[seen]).view(np.dtype((np.void, others[0].nbytes))),
                            return_inverse=True)
        copy = copy.ravel()[np.searchsorted(seen, q)]
        by = np.lexsort((q, copy, r))
        r, q, copy = r[by], q[by], copy[by]
        group = np.r_[True, (r[1:] != r[:-1]) | (copy[1:] != copy[:-1])]
        starts = np.flatnonzero(group)
        first = np.arange(len(r)) - starts[np.cumsum(group) - 1] < NAME_LINKS
        r, q = r[first], q[first]
    found = np.zeros(0, np.int64), np.zeros(0, np.int64), np.zeros(0, np.float32)
    batch = max(1, LINK_EXACT // mine.shape[1])
    for a in range(0, len(r), batch):
        rb, qb = r[a:a + batch], q[a:a + batch]
        like = exact_likeness(mine[rb], others[qb])
        sure = like >= least[rb, 0]
        found = strongest(*(np.concatenate([was, now]) for was, now in zip(found, (rb[sure], qb[sure], like[sure]))))
    return found


def exact_likeness(a, b):
    """Of rows of float16 vectors (as float32) of about unit length, a @ b each: exact in float64, in any order (each
    product a multiple of 2 ** -48, the sums under 2), rounded once to float32."""
    import numpy as np

    return np.einsum("ij,ij->i", a.astype(np.float64), b.astype(np.float64)).astype(np.float32)


def link_piece(rows, columns):
    """How alike each of some faces is to each of others (a test counts the sizes)."""
    return rows @ columns.T


def strongest(row, at, like):
    """Of pairs (row, at, how alike), the NAME_LINKS strongest of each row; of equals, the lowest `at`."""
    import numpy as np

    by = np.lexsort((at, -like, row))
    row = row[by]
    keep = np.arange(len(row)) - np.searchsorted(row, row) < NAME_LINKS
    by = by[keep]
    return row[keep], at[by], like[by]


class Likeness:
    """How alike faces are to each person's reference pictures (the nearest of them), a piece of faces at a time, of at
    most NAME_PIECE numbers: never a matrix of every face by every person. -9 for people without a picture."""

    def __init__(self, vec, refs, ref_person, people: int):
        import numpy as np

        self.vec, self.people = vec, people
        self.order = order = np.argsort(np.asarray(ref_person, np.int64), kind="stable")
        self.refs = refs[order]
        persons = np.asarray(ref_person, np.int64)[order]
        self.firsts = np.flatnonzero(np.r_[True, persons[1:] != persons[:-1]]) if len(persons) else persons
        self.persons = persons[self.firsts]  # those with a picture, in order
        self.rows = max(1, NAME_PIECE // max(1, len(refs) + len(self.persons) + people))

    def pieces(self, faces):
        """(faces of the piece, their likeness to each picture, to each person with one: self.persons)."""
        import numpy as np

        for a in range(0, len(faces), self.rows):
            some = faces[a:a + self.rows]
            like = self.vec[some] @ self.refs.T if len(self.refs) else np.zeros((len(some), 0), np.float32)
            yield some, like, np.maximum.reduceat(like, self.firsts, axis=1) if len(self.refs) else like

    def of(self, faces):
        """Pieces of (faces, faces x people): the likeness to everyone."""
        import numpy as np

        for some, _, each in self.pieces(faces):
            full = np.full((len(some), self.people), -9, np.float32)
            full[:, self.persons] = each
            yield some, full


def name_faces(vec, year, photo, refs, ref_person, labels, nots, people: int, report=lambda done, total: None,
               links=None):
    """vec: faces x dim, of unit length. year: of each face's photo, nan without a date. photo: an id per face.
    refs, ref_person: the reference pictures and whose each is (0 .. people - 1). labels: (face, person) somebody
    confirmed; nots: (face, person) somebody said a face is not. Returns the person of each face (-1: nobody) and how
    sure that is, as a likeness: 1 for a confirmed face; for a face a name reached along its links, the strongest of
    them to a face with that name, at least NAME_STRONG; else the likeness to the person's nearest reference picture.
    `report(done, total)` says how far it is. What it holds is bounded by the NAME_* sizes, whatever `people` is.
    `links`: a Links, which knows the links of the last naming."""
    import numpy as np

    n = len(vec)
    nobody = np.full(n, -1, np.int64), np.zeros(n, np.float32)
    if not people or (not len(refs) and not labels):
        return nobody  # no name to start from
    likeness = Likeness(vec, refs, ref_person, people)
    everyone = np.arange(n)
    not_of: dict[int, set[int]] = {}
    for face, p in nots:
        not_of.setdefault(face, set()).add(p)
    label_of = dict(labels)
    corrected = np.array(sorted(not_of.keys() | label_of.keys()), np.int64)
    picture_of = np.asarray(ref_person, np.int64)[likeness.order]  # whose each picture is, in likeness.refs' order
    # Each face's nearest person by the pictures, and the faces most like each picture.
    fallback, fallback_like = np.full(n, -1, np.int64), np.full(n, -9, np.float32)
    seed_like = np.full((NAME_SEEDS, len(refs)), -np.inf, np.float32)  # of each picture (in likeness.refs' order)
    seed_face = np.full((NAME_SEEDS, len(refs)), -1, np.int64)
    for some, like, each in likeness.pieces(everyone):
        if each.shape[1]:
            fallback[some] = likeness.persons[each.argmax(1)]
            fallback_like[some] = each.max(1)
            # A face somebody said is someone else, or not this person, starts no name of theirs: the look-alikes
            # corrected in Photos are often the very faces most like a picture.
            for r in np.flatnonzero(np.isin(some, corrected)):
                face = int(some[r])
                if face in label_of:
                    like[r, picture_of != label_of[face]] = -np.inf
                like[r, np.isin(picture_of, list(not_of.get(face, ())))] = -np.inf
            # The faces most like each picture: of these, and of those before.
            top = np.argpartition(-like, min(NAME_SEEDS, len(like)) - 1, axis=0)[:NAME_SEEDS]
            seed_like = np.concatenate([seed_like, np.take_along_axis(like, top, axis=0)])
            seed_face = np.concatenate([seed_face, some[top]])
            best = np.lexsort((seed_face, seed_like), axis=0)[-NAME_SEEDS:]
            seed_like, seed_face = np.take_along_axis(seed_like, best, axis=0), np.take_along_axis(seed_face, best, axis=0)
    for some, full in likeness.of(np.array(sorted(not_of), np.int64)):  # a few: their nearest but whom they aren't
        for face, row in zip(some, full):
            row[list(not_of[face])] = -9
            fallback[face], fallback_like[face] = int(row.argmax()), float(row.max())
    fallback[fallback_like < FACE_THRESHOLD] = -1

    start: dict[int, dict[int, float]] = {}  # face: person: how much of a name starts there
    for k, p in enumerate(picture_of):
        for like, face in zip(seed_like[:, k].tolist(), seed_face[:, k].tolist()):
            if like >= NAME_SEED_LEAST:
                start.setdefault(face, {})[int(p)] = max(start.get(face, {}).get(int(p), 0), like)
    for face, p in labels:
        start[face] = {p: 1.0}
    for face, p in nots:
        start.get(face, {}).pop(p, None)
    cols = np.array(sorted({p for named in start.values() for p in named}), np.int64)  # only those a name starts from
    starts = np.array(sorted(start), np.int64)
    at_once = max(1, NAME_STATE // max(n, 1))  # people whose names spread together
    groups = [cols[c:c + at_once] for c in range(0, len(cols), at_once)]
    links = links or Links(vec, year, photo)
    total, done = links.steps + NAME_ROUNDS * len(groups), 0

    def step():
        nonlocal done
        done += 1
        report(done, total)

    report(0, total)
    lo, hi, w = face_links(vec, year, photo, step, links)
    src, dst, raw = np.concatenate([lo, hi]), np.concatenate([hi, lo]), np.concatenate([w, w])
    del lo, hi, w
    # A name moves one link a round, so only faces as few links from where a name starts as there are rounds ever hold
    # any of it: the names spread over these alone, and the others stay at zero.
    near, front = np.zeros(n, bool), np.zeros(n, bool)
    near[starts] = front[starts] = True
    for _ in range(NAME_ROUNDS if len(src) else 0):
        more = dst[front[src]]
        more = more[~near[more]]
        if not len(more):
            break
        front[:] = False
        front[more] = near[more] = True
    del front
    # By face, those with as many links as each other together: then the links of so many faces are a matrix, whose
    # first rows are those of the faces near enough.
    many = np.bincount(src, minlength=n)
    by = np.lexsort((src, ~near[src], many[src]))
    src, dst, raw = src[by], dst[by], raw[by]
    del by
    degree = np.bincount(src, weights=raw, minlength=n)
    linked = degree > 0
    degree[~linked] = 1
    weight = (raw / np.sqrt(degree[src] * degree[dst])).astype(np.float32)
    del degree
    linked_to = []  # for each number of links there is: the faces with so many, whom each is linked to, how strongly
    end = 0
    near_with = np.bincount(many[near & linked], minlength=len(many) and int(many.max()) + 1)  # faces near, by links
    for k, faces in zip(*np.unique(many[linked], return_counts=True)):
        begin, end, of_near = end, end + k * faces, near_with[k]
        linked_to.append((src[begin:begin + k * of_near:k], dst[begin:begin + k * of_near].reshape(-1, k),
                          weight[begin:begin + k * of_near].reshape(-1, 1, k)))

    # The names spread along the links (label propagation), for a few people at a time: one person's name doesn't
    # change another's. What is kept of each face: the most of one name, whose, and of all.
    top, total_mass, spread = np.zeros(n, np.float32), np.zeros(n, np.float32), np.full(n, -1, np.int64)
    for group in groups:
        col = {int(p): c for c, p in enumerate(group)}
        first = np.zeros((len(starts), len(group)), np.float32)
        for r, face in enumerate(starts):
            for p, mass in start[face].items():
                if p in col:
                    first[r, col[p]] = mass
        not_pairs = [(face, col[p]) for face, p in nots if p in col]
        not_f = np.array([f for f, _ in not_pairs], np.int64) if not_pairs else None
        not_c = np.array([c for _, c in not_pairs], np.int64) if not_pairs else None
        state = np.zeros((n, len(group)), np.float32)
        state[starts] = first
        if not_f is not None:
            state[not_f, not_c] = 0
        per_step = max(1, NAME_PIECE // len(group))
        for _ in range(NAME_ROUNDS):
            if len(src):
                new = np.zeros_like(state)
                for some, others, how in linked_to:  # pieces of about per_step links
                    at_most = max(1, per_step // others.shape[1])
                    for a in range(0, len(some), at_most):
                        new[some[a:a + at_most]] = np.matmul(how[a:a + at_most], state[others[a:a + at_most]])[:, 0]
                state = new
                state *= NAME_KEEP
                state[starts] += (1 - NAME_KEEP) * first
                if not_f is not None:
                    state[not_f, not_c] = 0
            step()
        most = state.max(1)
        surer = most > top
        spread[surer] = group[state.argmax(1)[surer]]
        top[surer] = most[surer]
        total_mass += state.sum(1)
        del state
    reached = (top >= NAME_LEAST_MASS) & (top >= NAME_SHARE * np.maximum(total_mass, 1e-12))
    spread[~reached] = -1
    share = np.where(reached, top / np.maximum(total_mass, 1e-12), 0).astype(np.float32)
    del top, total_mass

    # Who each face is, and how sure: confirmed (3); a name that reached it (1 + its share); its nearest picture.
    owner = np.where(spread >= 0, spread, fallback)
    for face, p in labels:
        owner[face] = p
    # A person is in a photo once: the surest face keeps the name, the others take their next best. A face a name
    # reached that loses it already has evidence against the name it reached for: it takes another person only as
    # alike as a link (NAME_STRONG); the others go by today's rule (FACE_THRESHOLD).
    mine = np.flatnonzero(owner >= 0)
    mine = mine[np.lexsort((owner[mine], photo[mine]))]
    twice = (photo[mine][1:] == photo[mine][:-1]) & (owner[mine][1:] == owner[mine][:-1])
    mine = mine[np.isin(photo[mine], photo[mine][1:][twice])]

    def settle(faces, rows) -> None:
        """Of one photo's faces, and their likeness to everyone: who keeps whom, surest first."""
        choice = rows.copy()
        for r, face in enumerate(faces.tolist()):
            if face in label_of:  # whom somebody confirmed is who it is, and surer than any other
                choice[r] = -9
                choice[r, label_of[face]] = 3
                continue
            choice[r, list(not_of.get(face, ()))] = -9
            choice[r, choice[r] < (NAME_STRONG if spread[face] >= 0 else FACE_THRESHOLD)] = -9
            if spread[face] >= 0:  # surer than any picture says, but not the only one it could be
                choice[r, spread[face]] = 1 + share[face]
        persons = np.flatnonzero((choice > -9).any(0))
        choice = choice[:, persons]
        owner[faces] = -1
        while choice.size:
            f, q = np.unravel_index(choice.argmax(), choice.shape)
            if choice[f, q] <= -9:
                break
            owner[faces[f]] = persons[q]
            choice[f, :] = -9
            choice[:, q] = -9

    # A photo at a time, with as many whole photos at once as a piece of likeness holds: what this holds doesn't grow
    # with the faces or the people either.
    mine = mine[np.lexsort((mine, photo[mine]))]
    bounds = np.r_[0, np.flatnonzero(np.diff(photo[mine])) + 1, len(mine)] if len(mine) else np.zeros(1, np.int64)
    a = 0
    while a < len(bounds) - 1:
        b = a + 1
        while b < len(bounds) - 1 and bounds[b + 1] - bounds[a] <= likeness.rows:
            b += 1
        chunk = mine[bounds[a]:bounds[b]]
        full = np.concatenate([rows for _, rows in likeness.of(chunk)])
        for c in range(a, b):
            settle(mine[bounds[c]:bounds[c + 1]], full[bounds[c] - bounds[a]:bounds[c + 1] - bounds[a]])
        del full
        a = b

    # How sure: confirmed 1; a name that reached a face with links, the strongest link to a face of that name (at
    # least NAME_STRONG); otherwise, also for a face that kept its own name without a link, the nearest picture.
    score = np.zeros(n, np.float32)
    along = (owner >= 0) & (owner == spread) & linked
    score[along] = NAME_STRONG
    same = (owner[src] >= 0) & (owner[src] == owner[dst]) & along[src]
    np.maximum.at(score, src[same], raw[same])
    for some, full in likeness.of(np.flatnonzero((owner >= 0) & ~along)):
        score[some] = full[np.arange(len(some)), owner[some]]
    for face, p in labels:
        if owner[face] == p:
            score[face] = 1
    score[owner < 0] = 0
    return owner, np.minimum(score, 1)  # two copies of a photo: stored in float16, a hair over 1


# The photos of the index that a build keeps (live_photos: neither hidden nor deleted), `p` of face_photos: the faces
# named and the fingerprint of what they are named from both go by these, in one read.
LIVE_FACE_PHOTOS = ("face_photos p JOIN catalog.assets a ON a.source_id = p.source_id AND a.asset_id = p.asset_id "
                    "AND a.is_deleted = 0 AND a.is_hidden = 0")


def naming_inputs(db: sqlite3.Connection, faces, known_crops: set[str]) -> tuple[str, dict]:
    """The fingerprint of what the faces are named from, but the faces themselves (whose writes remove the stored
    one), and those inputs. `db`: the index, with the catalog attached as `catalog`, in one read transaction."""
    named = named_people(db, "catalog")
    people = sorted(set(named.values()))
    crops = dict(named_crops(db, named, "catalog"))
    refs = [(crop, crops[crop], vector) for crop, vector in db.execute(
        "SELECT crop_id, vector FROM face_crops WHERE model = ? AND vector IS NOT NULL ORDER BY crop_id", (faces.name,))
        if crop in crops and crop in known_crops]
    labels = []
    if db.execute("SELECT 1 FROM catalog.sqlite_schema WHERE name = 'asset_faces'").fetchone():
        labels = [(asset, n, named.get(person), named.get(other), x, y) for asset, n, person, other, x, y in db.execute(
            "SELECT asset_id, n, person_id, not_person_id, center_x, center_y FROM catalog.asset_faces "
            "WHERE source_id = ? ORDER BY asset_id, n", (SOURCE,))]
        labels = [label for label in labels if label[2] or label[3]]
    # The photos with faces that a build keeps, when they were taken, and their size, by which the confirmed faces
    # are placed.
    photos = db.execute(
        f"SELECT p.id, COALESCE(a.capture_epoch_ms, 0), COALESCE(p.width, 0), COALESCE(p.height, 0) FROM {LIVE_FACE_PHOTOS} "
        "WHERE p.model = ? AND EXISTS (SELECT 1 FROM faces f WHERE f.photo = p.id) ORDER BY p.id", (faces.name,)).fetchall()
    digest = hashlib.sha256(repr((NAMING, faces.name, people, [ref[:2] for ref in refs], labels)).encode())
    for _, _, vector in refs:
        digest.update(vector)
    digest.update(array("q", chain.from_iterable(photos)).tobytes())
    return digest.hexdigest(), {"people": people, "refs": refs, "labels": labels,
                                "taken": {photo: taken for photo, taken, _, _ in photos}}


def names_due(db: sqlite3.Connection, faces, digest: str) -> bool:
    stored = dict(db.execute("SELECT key, value FROM meta WHERE key IN ('names', 'names_inputs')"))
    return stored != {"names": faces.name, "names_inputs": digest}


def forget_names(db: sqlite3.Connection, photos: list[tuple[int]]) -> None:
    """Of photos whose faces are written: the names are of faces that are no longer."""
    if photos:
        db.executemany("DELETE FROM face_names WHERE photo = ?", photos)
        db.execute("DELETE FROM meta WHERE key = 'names_inputs'")


def reading(args: argparse.Namespace, index: Path) -> sqlite3.Connection:
    """The index and the catalog, read in one transaction."""
    db = sqlite3.connect(f"{index.resolve().as_uri()}?mode=ro", uri=True, timeout=30)
    db.execute("ATTACH ? AS catalog", (f"{(args.data_dir / 'catalog.db').resolve().as_uri()}?mode=ro",))
    db.execute("BEGIN")
    return db


def fingerprints(vectors):
    """Of float16 vectors, a BLAKE2b digest of each one's bytes, as three int64: the same vector always gives the same,
    and another one (read again, or of another model) another. Sums of the bits by fixed weights were cheaper, but two
    vectors with some signs turned could give the same."""
    import hashlib

    import numpy as np

    rows = np.ascontiguousarray(vectors).view(np.uint8).reshape(len(vectors), -1)
    return np.frombuffer(b"".join(hashlib.blake2b(row, digest_size=24).digest() for row in rows),
                         np.int64).reshape(-1, 3)


def links_made(faces, dim: int) -> str:
    """What stored links are of: another face model, size of its vectors or way of linking makes them of no use."""
    return f"{NAMING} {faces.name} {dim} {NAME_WINDOW} {NAME_LINKS} {NAME_STRONG} {LINK_SIG}"


LINK_SIG = "sig-2"  # change it with fingerprints()


def stored_links(db: sqlite3.Connection, made: str) -> dict | None:
    """The links of the last naming, as Links takes them; None when there are none, or of something else."""
    import numpy as np

    if not db.execute("SELECT 1 FROM sqlite_schema WHERE name = 'face_links'").fetchone():
        return None  # an index from before them
    row = db.execute("SELECT photo, n, year, sig, src, dst, likeness FROM face_links WHERE made = ?", (made,)).fetchone()
    if not row:
        return None
    photo, n, year, sig, src, dst, like = row
    faces, links = len(photo) // 8, len(src) // 4
    if (len(photo), len(n), len(year), len(sig), len(src), len(dst), len(like)) != \
            (8 * faces, 8 * faces, 8 * faces, 24 * faces, 4 * links, 4 * links, 4 * links):
        return None  # not what store_links wrote: all are worked out again
    stored = {"photo": np.frombuffer(photo, np.int64), "n": np.frombuffer(n, np.int64),
              "year": np.frombuffer(year, np.float64), "sig": np.frombuffer(sig, np.int64).reshape(-1, 3),
              "src": np.frombuffer(src, np.int32), "dst": np.frombuffer(dst, np.int32),
              "likeness": np.frombuffer(like, np.float32)}
    ends, like = np.concatenate([stored["src"], stored["dst"]]), stored["likeness"]
    if len(ends) and (ends.min() < 0 or ends.max() >= faces):
        return None
    # As few_strongest finds them: NAME_STRONG or more, and at most 1 but for float16's rounding of two unit vectors
    # (each up to 2 ** -11 longer); not a number is neither.
    return stored if np.all((like >= NAME_STRONG - LINK_ERROR) & (like <= 1 + 2.0 ** -9)) else None


def store_links(db: sqlite3.Connection, made: str, photo, number, year, sig, i, j, w) -> None:
    """The dated faces and their links (i, j, w: by face), for the next naming."""
    import numpy as np

    dated = np.flatnonzero(~np.isnan(year))
    place = np.full(len(year), -1, np.int32)
    place[dated] = np.arange(len(dated))
    db.execute("DELETE FROM face_links")
    db.execute("INSERT INTO face_links VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
               (made, photo[dated].astype(np.int64).tobytes(), number[dated].astype(np.int64).tobytes(),
                year[dated].astype(np.float64).tobytes(), sig[dated].astype(np.int64).tobytes(),
                place[i].tobytes(), place[j].tobytes(), w.astype(np.float32).tobytes()))


def name_all_faces(db: sqlite3.Connection, faces, args: argparse.Namespace,
                   report: Callable[[dict], None] = lambda event: None) -> dict | None:
    """Names the faces again when what they are named from changed. None when it didn't."""
    import numpy as np

    started = time.monotonic()
    known, _ = crops_known(db, faces, args)
    with closing(reading(args, args.data_dir / "index.db")) as read:
        try:
            digest, inputs = naming_inputs(read, faces, known)
        except sqlite3.Error as error:
            raise IndexFailure("catalog_unavailable", f"Can't read the catalog: {error}") from error
        if not names_due(db, faces, digest):
            return None

        def none_named() -> dict:
            with db:
                db.execute("DELETE FROM face_names")
                db.executemany("INSERT OR REPLACE INTO meta VALUES (?, ?)", [("names", faces.name), ("names_inputs", digest)])
            return {"named": 0, "confirmed": 0, "seconds": round(time.monotonic() - started, 1)}

        # Without a reference picture or a confirmed face, no name has anywhere to start: not even the faces are read.
        if not (inputs["refs"] or any(label[2] for label in inputs["labels"])):
            return none_named()
        # In one pass, as float16 pieces: counting them first walked every face and the catalog once more.
        ids, ns, pieces, sigs = array("q"), array("q"), [], []
        rows = read.execute(f"SELECT f.photo, f.n, f.vector FROM {LIVE_FACE_PHOTOS} JOIN faces f ON f.photo = p.id "
                            "WHERE p.model = ? ORDER BY f.photo, f.n", (faces.name,))
        while batch := rows.fetchmany(8192):
            some_ids, some_ns, vectors = zip(*batch)
            ids.extend(some_ids)
            ns.extend(some_ns)
            pieces.append(np.frombuffer(b"".join(vectors), np.float16).reshape(len(batch), -1))
            sigs.append(fingerprints(pieces[-1]))
        if not pieces:
            return none_named()
        dim = pieces[0].shape[1]
        photo, number = np.array(ids, np.int64), np.array(ns, np.int64)
        del ids, ns
        sig = np.concatenate(sigs)
        made = links_made(faces, dim)
        before = stored_links(read, made)
        vec = np.empty((len(photo), dim), np.float32)
        at = 0
        for piece in pieces:
            vec[at:at + len(piece)] = piece
            at += len(piece)
        del pieces
        boxes = {}  # of the photos with a confirmed face: photo: [(face, centre x, centre y)]
        for asset in {label[0] for label in inputs["labels"]}:
            for photo_id, width, height, n, x, y, w, h in read.execute(
                    f"SELECT p.id, p.width, p.height, f.n, f.x, f.y, f.width, f.height FROM {LIVE_FACE_PHOTOS} "
                    "JOIN faces f ON f.photo = p.id WHERE p.source_id = ? AND p.asset_id = ? AND p.model = ?",
                    (SOURCE, asset, faces.name)):
                face = int(np.searchsorted(photo, photo_id)) + n
                boxes.setdefault(asset, []).append((face, (x + w / 2) / width, (y + h / 2) / height))

    taken = inputs["taken"]
    year = np.array([taken.get(int(p), 0) for p in photo], np.float64)
    year = np.where(year != 0, year / (365.25 * 86400e3) + 1970, np.nan)
    person = {p: i for i, p in enumerate(inputs["people"])}
    refs = np.frombuffer(b"".join(v for _, _, v in inputs["refs"]), np.float16).reshape(-1, dim).astype(np.float32) \
        if inputs["refs"] else np.zeros((0, dim), np.float32)
    ref_person = [person[p] for _, p, _ in inputs["refs"]]
    placed = {}  # face: (distance, person, not)
    for asset, _, who, other, x, y in inputs["labels"]:
        near = min(((math.dist((x, y), (fx, fy)), face) for face, fx, fy in boxes.get(asset, ())), default=None)
        if near and near[0] <= NEAR_LABEL and (near[1] not in placed or near[0] < placed[near[1]][0]):
            placed[near[1]] = (near[0], who, other)
    labels = [(face, person[who]) for face, (_, who, _) in placed.items() if who]
    nots = [(face, person[other]) for face, (_, who, other) in placed.items() if other and other != who]
    begun = time.monotonic()

    def told(done: int, total: int) -> None:  # also when the app looks at the battery
        report({"event": "start", "stage": "names", "total": total, "provider": "cpu"} if done == 0
               else progress("names", done, total, begun, "cpu"))

    links = Links(vec, year, photo, number, sig, before, keep=True)
    del before
    owner, score = name_faces(vec, year, photo, refs, ref_person, labels, nots, len(person), told, links)
    del vec
    found = np.flatnonzero(owner >= 0)
    with db:
        db.execute("DELETE FROM face_names")
        db.executemany("INSERT INTO face_names VALUES (?, ?, ?, ?)",
                       ((int(photo[f]), int(number[f]), inputs["people"][owner[f]], float(score[f])) for f in found))
        db.executemany("INSERT OR REPLACE INTO meta VALUES (?, ?)", [("names", faces.name), ("names_inputs", digest)])
        if links.found is not None:
            store_links(db, made, photo, number, year, sig, *links.found)
    return {"named": len(found), "confirmed": len(labels), "seconds": round(time.monotonic() - started, 1)}


def status(args: argparse.Namespace, model, ocr, faces) -> dict:
    index = Index(args.data_dir / "index.db", model)
    photos = live_photos(args.data_dir / "catalog.db")
    state, known, texts, seen, found, crops, unnamed, unscored = index.state(), {}, {}, {}, {}, None, False, False
    if state == "ok":
        with closing(reading(args, index.path)) as db:
            known = embedded_rows(db)
            if has_ocr(db):
                texts = ocr_rows(db)
            if has_faces(db):
                seen = face_rows(db)
                found = dict(db.execute("SELECT photo, COUNT(*) FROM faces GROUP BY photo"))
                current_crops, crops = crops_known(db, faces, args)
                unnamed = names_due(db, faces, naming_inputs(db, faces, current_crops)[0])
                unscored = covers_missing(db, model)
    if crops is None:
        _, crops = crops_known(None, faces, args)
    stale = [p for p in photos if not embedded(known.get(p.id), p)]
    pending = sum(cached_image(args.cache_dir, p.thumbs + p.previews) is not None for p in stale)
    text = text_known(texts, ocr, photos, args.cache_dir, text_rule(model))
    looked_at = faces_known(seen, faces, photos, args.cache_dir)
    problem = gpu_problem()
    return {
        "index": state,
        "indexed": len(photos) - len(stale),
        "pending": pending,
        "no_image": len(stale) - pending,
        # Of those indexed, the ones the next build embeds again, from a thumbnail that wasn't here before.
        "sharper": sum(embedded(row := known.get(p.id), p) and sharper_image(args.cache_dir, p, row) is not None for p in photos),
        # Indexed from a preview and not already waiting on a thumbnail for faces (#644).
        "needs_thumbnail": count_needs_thumbnail(args.cache_dir, photos, known, seen, faces),
        "index_bytes": index.path.stat().st_size if state != "missing" else 0,
        "model": model.name,
        "revision": model.revision,
        "model_downloaded": model.downloaded(args.data_dir / "models"),
        "missing_bytes": {"model": model.missing_bytes(args.data_dir / "models"),
                          "face_model": faces.missing_bytes(args.data_dir / "models")},
        "provider": "cpu" if problem else "cuda",
        "provider_reason": problem or "NVIDIA GPU found",
        # What it can run on needs nothing more, or it is there.
        "gpu_runtime_downloaded": not problem and (not model.gpu_runtime or GPU_ENV_MARKER in os.environ
                                                   or gpu_runtime_downloaded()),
        "text": {key: text[key] for key in ("read", "skipped", "failed", *WAITING, "others", "thumbnail_only", "larger_here")},
        "text_model": ocr.name,
        "faces": {"found": sum(found.get(row.id, 0) for p in photos if current(row := seen.get(p.id), faces, p)),
                  "crops": len(crops), "names_due": unnamed, **{key: looked_at[key] for key in ("read", "failed", *FACES_WAITING)}},
        "face_model": faces.name,
        "covers_due": unscored,
    }


def open_index(args: argparse.Namespace, model) -> sqlite3.Connection:
    index = Index(args.data_dir / "index.db", model)
    state = index.state()
    if state == "missing":
        raise IndexFailure("index_missing", "There is no image index yet; build it first")
    if state == "mismatch":
        raise IndexFailure("index_mismatch", "The image index is from another version; build it again")
    return index.open()


def need_ocr(db: sqlite3.Connection) -> None:
    if not has_ocr(db):
        raise IndexFailure("ocr_missing", "The text in photos hasn't been read yet; build the index again")


def need_faces(db: sqlite3.Connection) -> None:
    if not has_faces(db):
        raise IndexFailure("faces_missing", "The faces in photos haven't been looked for yet; build the index again")


def describer(args: argparse.Namespace, model) -> Callable[[dict], dict]:
    """Gives the vector of a description, as the index stores those of photos, for the app to rank them by."""
    models = args.data_dir / "models"
    if not model.downloaded(models):
        raise IndexFailure("model_missing", "The model isn't downloaded; build the index first")
    embedder = model.text_embedder(models)

    def describe(request: dict) -> dict:
        [vector] = embedder.embed([request["text"]])
        return {"model": model.name, "revision": model.revision, "vector": b64encode(vector).decode()}
    return describe


def end_when_unread() -> None:
    """Ends this process when nobody can read what it prints any more."""
    output = select.poll()
    output.register(1, 0)  # an error is reported unasked; nothing else wakes it
    output.poll()
    os._exit(0)


def serve(load: Callable[[], Callable[[dict], dict]], idle: float) -> None:
    """Answers each line, an object like {"text": T}, with one, until the input ends or nothing comes for `idle` seconds.

    It must not outlive the app, also when it hangs in the model's code, where neither the end of the input is
    seen nor Python's signal handlers run: a SIGTERM ends it as it is, and so does the end of who reads."""
    signal.signal(signal.SIGTERM, signal.SIG_DFL)
    threading.Thread(target=end_when_unread, daemon=True).start()
    answer = load()
    begun = b""
    while select.select([0], [], [], idle)[0] and (more := os.read(0, 1 << 16)):
        *lines, begun = (begun + more).split(b"\n")
        for line in lines:
            print(json.dumps(answer(json.loads(line))), flush=True)


def larger(args: argparse.Namespace, model, ocr, faces) -> list[dict]:
    """The photos that a file of this size would help, newest first. medium: to read their text, before all
    those whose text hasn't been read. thumb: first photos waiting on a thumbnail for faces, then preview-embedded
    photos and videos that lack a cached thumbnail (#644); a build looks at each for everything once it arrives."""
    photos, cache = live_photos(args.data_dir / "catalog.db"), args.cache_dir

    def only_preview(photo: Photo, row: ReadRow | None) -> bool:
        return not files_to_read(cache, photo, row, True) and cached_image(cache, photo.previews) is not None

    with closing(open_index(args, model)) as db:
        db.execute("BEGIN")
        if args.size == "thumb":
            need_faces(db)
            rows, known = face_rows(db), embedded_rows(db)
            for_faces = [photo for photo in photos if not photo.video and not current(row := rows.get(photo.id), faces, photo)
                         and not files_to_read(cache, photo, row, True)]
            seen_ids = {photo.id for photo in for_faces}
            for_sharper = [photo for photo in photos if photo.id not in seen_ids
                           and needs_thumbnail(cache, photo, known.get(photo.id))]
            found = for_faces + for_sharper
        else:
            need_ocr(db)
            rows = ocr_rows(db)
            photos = [photo for photo in photos if (row := rows.get(photo.id)) and not outdated(row, photo)]
            found = [photo for photo in photos if unread(row := rows[photo.id], ocr) and only_preview(photo, row)]
            found += [photo for photo in photos if not unread(row := rows[photo.id], ocr) and improvable(row)]
    return [{"source": photo.source_id, "id": photo.asset_id} for photo in found]


def text(args: argparse.Namespace, model) -> list[dict]:
    """What was read in these photos."""
    state = "CASE WHEN o.state <> 'skipped' THEN o.state WHEN o.model IS NULL THEN 'waiting' WHEN o.rendition IS NULL THEN 'failed' ELSE 'read' END"
    columns = f"o.source_id, o.asset_id, {state}, o.rendition, o.width, o.height"  # as IndexReader::readText says it
    with closing(open_index(args, model)) as db:
        db.execute("BEGIN")
        need_ocr(db)
        results = []
        for wanted in args.ids:
            source, _, asset = wanted.partition(":")
            for key in ((SOURCE, wanted), (source, asset)):  # an ID may contain a colon itself
                if row := db.execute(f"SELECT {columns}, t.text FROM ocr o LEFT JOIN ocr_text t ON t.rowid = o.id "
                                     "WHERE o.source_id = ? AND o.asset_id = ?", key).fetchone():
                    break
            else:
                row = (*((SOURCE, wanted) if source != SOURCE else (source, asset)), None, None, None, None, None)
            results.append(dict(zip(("source", "id", "state", "rendition", "width", "height", "text"), row)))
        return results


# --- the reader (#994) -----------------------------------------------------------------------

READER_SPARE_MEMORY = 1 << 30  # of the GPU, for the desktop that shares it
READER_SPARE_DISK = 300_000_000


def reader_problem(reader) -> tuple[str, str] | None:
    """Why the reader can't ever run on this computer: a code for `reader status`, and in words."""
    if problem := gpu_problem():
        return {OLD_DRIVER: "old_driver", OLD_GPU: "old_gpu"}.get(problem, "no_gpu"), problem
    memory = gpu_memory()
    if memory and memory[1] < reader.gpu_memory + READER_SPARE_MEMORY:
        return "gpu_memory", "the GPU has too little memory"
    return None


def need_gpu(reader) -> None:
    if problem := reader_problem(reader):
        raise IndexFailure("gpu_unavailable", f"Photos can't be checked on this computer: {problem[1]}")


@contextmanager
def on_the_gpu():
    """The reader's work there. What goes wrong is an error: the processor, seconds a photo, never takes over."""
    try:
        yield
    except Exception as error:  # onnxruntime raises its own types, all plain Exceptions
        raise IndexFailure("gpu_unavailable", f"The GPU failed: {last_line(error)}") from error


def open_reader(args: argparse.Namespace, reader):
    """The reader on the GPU, if that has room. A build would stay on the processor for its whole run if it lost the
    GPU, so while there is one the reader leaves it the memory it may take."""
    need = reader.gpu_memory + (GPU_MEMORY_LIMIT if building(args.data_dir) else 0)
    if (memory := gpu_memory()) and memory[0] < need:
        raise IndexFailure("gpu_busy", "Other programs, or the indexing of photos, are using the GPU's memory")
    with on_the_gpu():
        return reader.session(args.data_dir / "models")


def reader_status(args: argparse.Namespace, reader) -> dict:
    models, problem = args.data_dir / "models", reader_problem(reader)
    return {"usable": problem is None, "reason": problem and problem[0], "ready": reader.ready(models),
            "missing_bytes": reader.left_bytes(models),
            "runtime_downloaded": not problem and (not reader.gpu_runtime or gpu_runtime_downloaded(READER_DEPENDENCIES))}


def get_reader(args: argparse.Namespace, reader, argv: list[str], report: Callable[[dict], None]) -> None:
    """Downloads the weights, makes the reader's file from them and tries it. Whatever stops it, the next run goes on:
    with the rest of the download, or after it. `ready.json`, without which nothing uses the reader, comes last."""
    if not (args.data_dir / "catalog.db").is_file():
        raise IndexFailure("catalog_unavailable", f"No catalog in {args.data_dir}")
    need_gpu(reader)
    if GPU_ENV_MARKER not in os.environ:  # as in build()
        os.nice(10)
    models, marker = args.data_dir / "models", reader.marker(args.data_dir / "models")
    with take_lock(args.data_dir, "reader.lock", "The reader is already being downloaded"):
        shutil.rmtree(marker.parent / "making", ignore_errors=True)  # of a run that was killed
        if not reader.ready(models):
            reader.drop_others(models)
            marker.unlink(missing_ok=True)  # after that: until then it tells whose files they are

        def needed() -> int:
            need = reader.left_bytes(models) + (0 if reader.made(models) else sum(file.size for file in reader.made_files))
            return need and need + READER_SPARE_DISK

        if shutil.disk_usage(args.data_dir).free < (need := needed()):
            raise IndexFailure("no_space", f"It needs {need / 1e9:.1f} GB of free disk space", needed_bytes=need)
        if reader.gpu_runtime and GPU_ENV_MARKER not in os.environ:
            raise IndexFailure("download_failed", restart_on_gpu_runtime(argv, report, READER_DEPENDENCIES))
        values = None
        if not reader.ready(models):
            try:
                fetch_reader(reader, models, report)
                values = self_check(reader, open_reader(args, reader))
                new = marker.with_suffix(".new")
                new.write_text(json.dumps(reader.versions()))
                os.replace(new, marker)
            except (IndexFailure, OSError) as error:
                cause = error.__cause__ if isinstance(error, IndexFailure) else error
                if isinstance(cause, OSError) and cause.errno in DISK_FULL:
                    raise IndexFailure("no_space", "The disk is full", needed_bytes=needed()) from error
                raise
            finally:
                shutil.rmtree(marker.parent / "making", ignore_errors=True)
        report({"event": "done", "self_check": values})


def fetch_reader(reader, models: Path, report: Callable[[dict], None]) -> None:
    """The reader's file and its tokenizer, as far as they aren't here."""
    if any(not reader.here(models, file) for file in reader.wanted(models)):
        reader.download(models, report)
    if not reader.made(models):
        started = time.monotonic()
        report({"event": "start", "stage": "reader", "total": reader.layers, "provider": "cpu"})
        reader.make(models, lambda done: report(progress("reader", done, reader.layers, started, "cpu")))
    reader.path(models, reader.weights).unlink(missing_ok=True)  # the made file's checksum matched: no more use


def self_check(reader, session) -> list[float]:
    """Whether this GPU and runtime compute what they should: a picture with a question that fits and one that doesn't."""
    with on_the_gpu():
        picture = session.drawn()
        values = [round(session.read(question, [picture])[0], 4) for question, _ in reader.known]
    if any(abs(value - known) > reader.margin for value, (_, known) in zip(values, reader.known)):
        raise IndexFailure("self_check_failed", f"The GPU doesn't give the expected answers: {values}")
    return values


def checker(args: argparse.Namespace, reader, argv: list[str]) -> Callable[[dict], dict]:
    """Gives for each of some photos how likely it answers a question, null for one without an image that can be read."""
    need_gpu(reader)
    if not reader.ready(args.data_dir / "models"):
        raise IndexFailure("checker_missing", "What checks photos isn't downloaded, or is from another version")
    if reader.gpu_runtime and GPU_ENV_MARKER not in os.environ:
        if not uv_path():
            raise IndexFailure("gpu_unavailable", "uv not found")
        become(argv, READER_DEPENDENCIES)
    session = open_reader(args, reader)

    def check(request: dict) -> dict:
        pictures = small_images(args, request["photos"], session.load)
        there = [at for at, picture in enumerate(pictures) if picture is not None]
        found: list[float | None] = [None] * len(pictures)
        with on_the_gpu():
            for at, p in zip(there, session.read(request["text"], [pictures[at] for at in there])):
                found[at] = round(p, 4)
        return {"p": found}
    return check


def small_images(args: argparse.Namespace, wanted: list[str], load: Callable[[str], object]) -> list:
    """What `load` makes of each photo's thumbnail, else of its preview; None for one with neither."""
    if not wanted:
        return []  # to live_photos_since() that means all
    names = [(photo, photo.removeprefix(f"{SOURCE}:")) for photo in wanted]  # an ID may contain a colon itself
    photos = {photo.asset_id: photo for photo in
              live_photos_since(args.data_dir / "catalog.db", frozenset(chain.from_iterable(names)), None)[0]}

    def image(photo: Photo | None):
        for rel in (*photo.thumbs, *photo.previews) if photo else ():
            if path := cached_image(args.cache_dir, (rel,)):
                with suppress(Exception):  # Pillow raises many types for a damaged file
                    return load(path)
        return None
    return [image(photos.get(name) or photos.get(short)) for name, short in names]


# --- command line ----------------------------------------------------------------------------

def reporter(as_json: bool) -> Callable[[dict], None]:
    """Prints build events: JSON lines, or short text. Repeating ones at most twice a second."""
    last = 0.0

    def report(event: dict) -> None:
        nonlocal last
        kind = event["event"]
        if kind in ("progress", "download"):
            whole = event.get("done", event.get("done_bytes")) == event.get("total", event.get("total_bytes"))
            if not whole and not event.get("last") and time.monotonic() - last < (0.5 if as_json else 5):
                return
            last = time.monotonic()
        if as_json:
            print(json.dumps(event), flush=True)
            return
        print({
            "download": "Downloading the model: {done_bytes:,} of {total_bytes:,} bytes",
            "gpu_runtime_download": "Installing the GPU runtime (about 2.4 GB, once)",
            "warning": "{message}",
            "start": "Naming the faces: {total} steps" if event.get("stage") == "names" else
                     "Making its file, in {total} steps" if event.get("stage") == "reader" else
                     {"images": "Indexing", "text": "Reading the text in", "faces": "Looking for faces in"}.get(
                         event.get("stage"), "") + " {total} photos on {provider}",
            "progress": "{done} of {total} ({rate} a second)",
            "done": "Indexed {indexed}, again from a thumbnail {sharpened}, removed {removed}, unreadable {failed}, "
                    "no cached image {skipped_no_image}; read the text in {text[read]}, found {faces[found]} faces in {faces[read]}"
                    if "indexed" in event else "Ready to check photos" if "self_check" in event
                    else "Named {names[named]} faces" if event.get("names") else "The names were current",
        }[kind].format(**event), flush=True)
    return report


def printable(value) -> str:
    """What is written in a photo must not control the terminal."""
    return "".join(c if c.isprintable() else " " for c in str(value))


def positive(value: str) -> int:
    if (number := int(value)) < 1:
        raise ValueError(value)
    return number


def parse(argv: list[str]) -> argparse.Namespace:
    class Parser(argparse.ArgumentParser):
        def error(self, message: str):
            raise IndexFailure("usage", message)

    def xdg(variable: str, default: str) -> Path:  # as QStandardPaths: a relative value doesn't count
        base = os.environ.get(variable, "")
        return (Path(base) if os.path.isabs(base) else Path.home() / default) / "chitra"

    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--data-dir", type=Path, default=xdg("XDG_DATA_HOME", ".local/share"))
    common.add_argument("--cache-dir", type=Path, default=xdg("XDG_CACHE_HOME", ".cache"))
    parser = Parser(prog="chitra_index.py", description="Chitra's local image index")
    commands = parser.add_subparsers(dest="command", required=True, parser_class=Parser)
    command = commands.add_parser("build", parents=[common], help="index photos that aren't yet")
    command.add_argument("--limit", type=positive, help="index at most this many, newest first")
    command.add_argument("--batch", type=positive, help="photos per batch (default: 16 on a GPU, 2 on the CPU)")
    command.add_argument("--photo", action="append", metavar="ID",
                         help="only look at this photo again (can be repeated), if it has a larger image now: its text, its "
                              "faces and, if it is indexed, what it shows; index nothing new")
    command.add_argument("--cpu", action="store_true", help="don't use the GPU")
    command.add_argument("--gentle", action="store_true", help="on battery: use the CPU sparingly; a GPU is used as ever")
    command.add_argument("--no-names", action="store_true",
                         help="more builds follow: leave out what comes last, which is naming the faces (`name` does that too) and "
                              "reading the text of photos that don't look like they hold any")
    command.add_argument("--json-progress", dest="json", action="store_true")
    command = commands.add_parser("name", parents=[common], help="name the faces again, if what they are named from "
                                  "changed (a build of all does, a build of some photos doesn't)")
    command.add_argument("--json-progress", dest="json", action="store_true")
    command = commands.add_parser("status", parents=[common], help="what is indexed")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("embed", parents=[common], help="the vector of a description, in base64")
    texts = command.add_mutually_exclusive_group(required=True)
    texts.add_argument("--text")
    texts.add_argument("--serve", action="store_true", help="read descriptions from standard input instead, "
                       '{"text": TEXT} a line, until it ends or none comes for a while')
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("text", parents=[common], help="the text read in photos")
    command.add_argument("ids", nargs="+", metavar="[SOURCE:]ID")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("larger", parents=[common], help="photos that need a larger image than is cached")
    command.add_argument("size", choices=("medium", "thumb"), help="medium: to read text; thumb: to find faces")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("reader", parents=[common], help="the model that checks photos, on an NVIDIA GPU only")
    command.add_argument("action", choices=("status", "get"), help="get: download it (4.3 GB) and make it ready")
    command.add_argument("--json", "--json-progress", dest="json", action="store_true")
    command = commands.add_parser("check", parents=[common], help="how likely each photo fits a description, 0 to 1")
    texts = command.add_mutually_exclusive_group(required=True)
    texts.add_argument("--text")
    texts.add_argument("--serve", action="store_true", help="read from standard input instead, "
                       '{"text": TEXT, "photos": [ID, ...]} a line, until it ends or none comes for a while')
    command.add_argument("ids", nargs="*", metavar="[SOURCE:]ID")
    command.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    if args.command == "build":
        args.photo = frozenset(args.photo or ())
    if args.command == "check" and args.serve == bool(args.ids):
        parser.error("check takes photos with --text, and none with --serve")
    return args


def main(argv: list[str], model=None, ocr=None, faces=None, reader=None) -> int:
    model, ocr, faces, reader = model or Siglip2(), ocr or PpOcr(), faces or Faces(), reader or Reader()
    as_json = "--json" in argv or "--json-progress" in argv
    os.umask(0o077)

    def cancel(*_):
        raise Cancelled

    signal.signal(signal.SIGINT, cancel)
    signal.signal(signal.SIGTERM, cancel)
    try:
        args = parse(argv)
        if args.command == "build":
            build(args, model, ocr, faces, argv, reporter(as_json))
        elif args.command == "name":
            name_now(args, model, faces, reporter(as_json))
        elif args.command == "status":
            result = status(args, model, ocr, faces)
            print(json.dumps(result) if as_json else "\n".join(f"{k}: {v}" for k, v in result.items()))
        elif args.command == "embed" and args.serve:
            serve(partial(describer, args, model), SERVE_IDLE_SECONDS)
        elif args.command == "reader" and args.action == "get":
            get_reader(args, reader, argv, reporter(as_json))
        elif args.command == "reader":
            result = reader_status(args, reader)
            print(json.dumps(result) if as_json else "\n".join(f"{k}: {v}" for k, v in result.items()))
        elif args.command == "check" and args.serve:
            serve(partial(checker, args, reader, argv), SERVE_IDLE_SECONDS)
        elif args.command == "check":
            result = checker(args, reader, argv)({"text": args.text, "photos": args.ids})
            print(json.dumps(result) if as_json else "\n".join(f"{photo}  {p}" for photo, p in zip(args.ids, result["p"])))
        else:
            result = text(args, model) if args.command == "text" \
                else describer(args, model)({"text": args.text}) if args.command == "embed" \
                else larger(args, model, ocr, faces)
            rows = [result] if args.command == "embed" else result
            print(json.dumps(result) if as_json else "\n".join(
                "  ".join(printable(value) for value in row.values() if value is not None) for row in rows))
        return 0
    except Cancelled:
        code, message, more = "cancelled", "Stopped; what was indexed is kept", {}
    except IndexFailure as failure:
        code, message, more = failure.code, str(failure), failure.more
    except Exception as error:  # the caller reads JSON, not a traceback
        code, message, more = "internal", f"{type(error).__name__}: {error}", {}
    if as_json:
        print(json.dumps({"error": {"code": code, "message": message, **more}}), flush=True)
    else:
        print(message, file=sys.stderr)
    return EXIT[code]


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
