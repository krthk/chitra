# Image Index, Search & People

Part of [Architecture](../architecture.md).

## Image index (#435, #445)

`share/index/chitra_index.py` (installed as `share/chitra/index/chitra_index.py`) makes the index by which
photos are found by description, by likeness, by the text in them or by who is in them (#446). It is a separate program with its own dependencies:
the app and `chitra-sync` never load or start it by themselves, and it does nothing in the
background. One command is one process (one of them, [`embed --serve`](#the-description-helper-561), is kept for a while), run as `uv run --script chitra_index.py …`; uv
installs the dependencies named in the script on first use and starts them offline after.
Only `build` and [`reader get`](#the-reader-994) may download. Everything that asks (`chitra index status`, `chitra search`, an
agent's included, and the app) runs it with uv's `--offline`, so it also answers without a
network: with the runtime not in uv's cache it fails instead. The script switches off onnxruntime's telemetry, which would
otherwise contact Microsoft. The worker is the only one that writes
`index.db` and the only place its tables are defined; the app also [reads it](#reading-the-index-559-560).

- **Model:** SigLIP 2 base, patch 16, 384 px (Apache 2.0), as fp16 ONNX from
  `onnx-community/siglip2-base-patch16-384-ONNX`, pinned to a revision and checksums. The
  first `build` downloads it (756 MB), and the face models below (39 MB); nothing uses the network after that. Once it is
  there, the build removes the folders of the models used before it (`RETIRED_MODELS`). The smaller
  int8 weights are not an option: they push expected photos out of the top results.
- **GPU:** `build` runs on an NVIDIA GPU of the GTX 16 or RTX 20 series or newer (`MIN_COMPUTE_CAPABILITY`) with driver 580 or newer, and otherwise on the CPU;
  other vendors' GPUs are not supported. The script declares the CPU runtime (380 MB). When
  there is a usable GPU, `build` restarts itself on a second dependency set with CUDA
  (2.4 GB), so machines without one never download it. If that can't be installed, or CUDA
  doesn't start or fails midway, a `warning` says so and the CPU does the rest. `embed` always uses the CPU, where
  a single text is quicker than starting CUDA.
- **`index.db`:** `embeddings(source_id, asset_id, image_key, vector, rendition)`, one row per photo
  (1.7 kB each, about 510 MB at 300k), and `meta(key, value)`: format version, model,
  revision, dimension and dtype. `vector` is 768 little-endian float16 of unit length, so
  a dot product is the cosine similarity. `image_key` is a hash of the thumbnail's cache key
  (`assets.edited_thumb_checksum`, else the master's); it changes when the photo is edited, and the photo is then embedded
  again once the new thumbnail or preview is cached. Until then it keeps the vector it has. If the format
  version or dtype in `meta` differs, the next build starts over with an empty index. If only the model does, it
  first removes the vectors and names the new model, in one transaction, and keeps the text and faces: they
  don't depend on it, and took downloads and hours. It does so before it downloads the new model, because the
  app refuses an index of another model: text and people can then be searched while photos are embedded
  again, and also when the download fails. The catalog is opened read-only.
- **From which file:** the cached thumbnail, else the preview, whose 192 pixels are fewer than the model takes, so
  that details are found less well. `rendition` says which: `thumb`, `preview`, or null in an index from before
  that was recorded (`build` adds the column in place). A vector that isn't from a thumbnail is made again
  by the first `build` that finds one cached, after the new and edited photos; if the photo was `skipped` for
  its text, that is decided again by the new vector, and what was read in it stays. `build --photo` does the same for the photos it names, so a
  thumbnail just fetched counts before the cache drops it. It reads only those photos, from the catalog and from the
  index (#822), so a batch costs the same in any library: the rows of others stay as they are, also those of a photo
  hidden or deleted since. These leave in the next `build` of all, with which every `chitra index` begins; until
  then no search finds them, as each goes by the catalog. A vector from a thumbnail stays when the thumbnail leaves the cache.
- **Text in photos:** after embedding, and again at the very end, `build` reads text with PP-OCRv6 small (Apache 2.0)
  through `rapidocr`, whose package contains the model files (31 MB, checksums verified), so
  there is no second model download. It knows Latin scripts, Chinese and Japanese; Cyrillic,
  Korean, Arabic and Thai, among others, are not in its alphabet.
  - *Which photos:* every photo (#993), and a video's still. Some are *chosen*: they are read right after embedding, and only for them
    is a larger image worth a download. Those are screenshots by media kind, and photos whose vector has a cosine
    similarity of at least 0.068 to one of 14 prompts ("a receipt", "a sign with text", …).
    On test pictures that chose every document or sign with ten or more words and 13% of
    ordinary photos, but only a third of the ordinary photos with a few words somewhere (measured with the
    224 px model at 0.07; 0.068 chooses the same share with this one, #596). All others are read last in a build, after the faces,
    covers and names: words on a shirt, a banner or a shop front. On a slow computer that takes hours, and nothing else waits for it:
    a build of all reads them for two minutes (`OTHERS_SECONDS`, looked at after each photo; the time asleep counts) and ends, and a build with `--photo` or `--no-names` leaves
    them alone, so fetching goes as fast as without them. Whoever started the build starts the next one while `done.text.more` says that it
    helps: [`AutoIndex`](#keeping-the-index-up-to-date-481) after anything more urgent, `chitra index` at once. So a build that has only them
    to do must start fast: it looks for their files as each comes up, a thousand rows at a time, and restarts on the GPU runtime before anything else, unless that has to be downloaded first. If it ends with more of them to read, its closing counts go by the catalog, too.
    One of them that is chosen later (iCloud says that it is a screenshot, a sharper thumbnail, other prompts) is read again, as `waiting`, unless its text
    is this model's from a medium or original: that is as good as it gets, and the larger image may have left the cache since.
  - *From which file:* the cached medium size; else, as in the viewer, the cached original of a
    photo without edits, if Pillow can open it (not HEIC or RAW); else the thumbnail. A preview
    is too small. A photo read from its thumbnail is read again by the first `build` that finds
    a larger file. One that can't be decoded, or that just left the cache, is passed over for the
    next, or for the text already read. Everything is decoded at 2048 pixels at most. A photo that wasn't chosen is read
    once, from the best of these that is in the cache by then. With only a preview it waits until the thumbnail is there, which is
    downloaded for its faces anyway; nothing is downloaded for its text, and a larger image that comes later isn't read.
  - *Tables:* `ocr` has a row for every photo looked at. `state` is `read`, `skipped` (not chosen: unlikely
    to hold text), `failed` (no image of it can be decoded) or `waiting`. A `skipped` photo that was read stays `skipped`, with its text and the
    columns of a `read` one: `model` is null, or an older model's name, while it is still to be read, and with a `model` but no `rendition`
    its thumbnail couldn't be decoded. So an index from before all were read needs no change: its skipped photos are read by the next builds, and no other.
    A photo whose reading
    fails for another reason, such as memory running out, is tried again by the next build.
    `rule` is a hash of the model's name and revision, the prompts and the threshold: when it changes, or a skipped photo
    turns out to be a screenshot, the photo is looked at again. One that is `read` stays so, with its text,
    whatever the new rule would say. A skipped one that is chosen now becomes `waiting`; what was read in it can be searched until it is read again. When the thumbnail's key (`image_key`) or
    that of the medium or original it was read from (`medium_key`) is no longer the photo's, it was edited:
    `build` removes its row and text before doing anything else. `ocr_text(text)` is an FTS5
    table on the same row ids, with lines in reading order. A build adds both to an older index
    without embedding anything again, and `meta` has a row `ocr` once photos have been chosen.
  - *Fetching* (`chitra index --fetch`): after the build, the command takes the
    first photos of `larger medium`, up to `--fetch-limit`, [downloads](cli-and-mcp.md#downloads-for-the-commands-500-619) their medium
    size as `chitra export` does, and names those that arrived in `build --photo`. The files opened
    longest ago are evicted within seconds of downloads arriving, so 50 are downloaded and read before the next 50. Medium sizes
    of a few MB fit that way, but it isn't guaranteed: a very small `limit_gb`, or previews that
    take up most of the limit, leave less room, and iCloud may have only a large original to
    offer. A file evicted before it was read changes nothing, and the photo is
    offered again by the next `--fetch`.
  - *Limits:* FTS5's `unicode61` takes a run of Chinese or Japanese as one word, so only its
    beginning can be searched for.
  - The text is whatever someone wrote in a picture. Treat it as untrusted.
- **Faces (#446):** after the text of the chosen photos, `build` finds the faces in each photo with YuNet (MIT) and turns each
  into 128 numbers with SFace (Apache 2.0), both from OpenCV's model zoo, pinned and
  downloaded like the first model. Two pictures of one person give similar vectors. iCloud says who
  has a name and keeps a few reference pictures of their face ([People](catalog-and-cache.md#people-and-face-crops-migration-019)),
  but not which photos they are in. The end of each build [names every face](#names-679) from those pictures and the
  faces somebody confirmed in Apple Photos, so a person named, merged or given another picture needs no second look at
  any photo, only at the picture and a new naming.
  - *Which photos and files:* every photo but not videos, from the same file as text: the cached
    medium size, else a readable original of an unedited photo, else the thumbnail. A photo looked at in its thumbnail is
    looked at again once a larger file is cached.
  - *Fetching* (`chitra index --fetch-thumbnails`, never by itself): as for text, with the thumbnails of
    `larger thumb`, 1,000 at a time. Each batch starts the worker and the GPU, hence more than for text. Thumbnails have up to three quarters of the
    cache limit, less the previews. Over that, `ThumbnailCap` removes those of the oldest photos until a tenth is free: at
    the smallest automatic limit (2 GiB) up to 150 MB, room for several batches. A batch of the oldest photos can
    lose files to such a pass before it is read; the next run offers them again. Each batch is also embedded
    again, from its thumbnails. Once looked at, a photo doesn't need its thumbnail any more. The sidecar queues these downloads behind the thumbnails on screen.
  - *Small faces:* the picture is shrunk or enlarged to YuNet's 640 pixels; one longer than 800 is also
    looked at in overlapping parts at 1200, for faces the first look is too coarse for. Faces under
    16 pixels wide are dropped. In a 480-pixel thumbnail, faces of 20 pixels are nearly all found and
    recognised, about half of those of 16, none below; in a 2048-pixel medium, nine in ten of 32.
  - *Tables:* `face_photos` has a row for every photo looked at (`read`, or `failed` when no file can be
    decoded), with the columns of `ocr`; `faces(photo, n, x, y, width, height, score, vector)` has one
    per face, in pixels of an image of the size in `face_photos`: 325 bytes a face, so about 200 MB for
    500,000 faces in 300,000 photos. `face_crops(crop_id, file, model, vector)` holds the
    reference pictures of people with a name; `file` says which one was looked at, by its size and time. One that arrived
    or was replaced since counts after the next build (`faces.crops` in `status` says how many do not yet). `meta` has a row `faces` once the stage has begun. An older
    index gains all of it without redoing the rest, and an edit removes a photo's faces as it does its text.
  - *A match* (today's rule, for a face no name reaches, and for every face of an index without names): a face belongs
    to the person with the reference picture most similar to it, among everyone with a
    name (merged people are one, and people sharing a name are searched as one), if the cosine similarity is at
    least 0.46. `--min-person` moves that bar, never whom the face belongs to. SFace's authors use 0.363,
    chosen for comparing two pictures; a library compares each person with every face in it. With 60 people
    named among 13,233 press photos (LFW), one reference picture of each found 98% of a person's other photos
    and 5 of someone else at 0.42, against 99% and 18 at 0.363. Nearly all of those 5 were people without
    a name; with 150 named, a bar alone would add 1.8 of other named people to each.
    Requiring a distance to the second-best person too gained little up to 0.05. Large age gaps and profiles
    do much worse: about two thirds and 60% of such pairs reach 0.42. Relatives can pass for each other.
    The default is 0.46 rather than 0.42 because on a real library most faces between the two were too small
    or unclear to judge. When a person's best match anywhere in the index is under 0.50, `chitra search` says
    the matches are unsure. iCloud's pets (`people.detection_type` 3) are left out of matching altogether.
  - <a id="names-679"></a>*Names (#679):* one picture of a person, or several of them as a baby, is too little to go by
    on its own: with today's rule one of two siblings was given the other's baby photos.
    Somebody's own corrections in Apple Photos reach iCloud as confirmed faces (`asset_faces`, #695). So the last
    step of a `build` without `--photo`, and `name` after builds of some photos, names every face at once
    (`name_faces` in the worker, in numpy). Without a reference picture or a confirmed face it has nothing to start
    from and doesn't read the faces.
    1. Each face with a date is linked to the 10 faces most like it, 0.65 or more, among those of photos taken within
       half a year, never of its own photo. The step compares 512 faces with 8,192 of their window at a time and keeps
       10 links a face: one child's thousands of faces in a year, all alike, once made a version that kept every pair
       above a bar run the machine out of memory. Those within the float32 product's error of a face's tenth, or of
       0.65, are worked out again exactly (in float64, exact for float16 vectors in any order) and chosen by that, of
       equals the face first in time: so the links are the same whatever the pieces they were worked out in.
       Each naming keeps its links in `face_links`: one row with every dated face named, by photo and `n`, its
       date, a fingerprint of its vector, and its 10 links. The next naming works out again only the links of faces
       that are new, re-dated or read again (or of another model), and of those that had a link to one of them or to
       a face that is gone (hidden, deleted, without a date); the others keep theirs and take any new face stronger
       than their tenth. What is the same is decided by what the faces are, not by who wrote them, so no write to
       `faces` needs to know of it; another face model, size of vector or way of linking (`made`) means all of them.
       The links, and so the names and scores, are those of a naming from nothing, to the last bit.
    2. Names start at the confirmed faces (weight 1), each placed on the index's face of that photo whose centre is
       nearest, if within 0.08 of the picture, and at the 5 faces most like each reference picture (0.6 or more,
       weighted by likeness), leaving out faces confirmed as someone else or said not to be that person: the
       look-alikes somebody corrected are often the very faces most like a picture. They spread along the links (label propagation: 0.9 kept a round, 40 rounds), for as
       many people at a time as 16 M numbers hold (55 at 300,000 faces): one person's name doesn't change another's.
       A name goes one link a round, so it spreads only over the faces within 40 links of where one starts: the others
       hold none, and the step leaves them alone. A face takes a name that holds half or more of what reaches it.
    3. A face no name reaches goes by today's rule. A face somebody said is not someone ("Not Ana") is never theirs.
       A confirmed face is its person.
    4. A person is in a photo once: the surest face keeps the name (a confirmed one first, then one a name reached,
       then by the pictures), the others take their next best by the pictures, or nobody. A face a name reached that
       loses it takes another person only at 0.65 or more (as alike as a link), since it already lost the name the
       links gave it; a face no name reached, at 0.46 or more. This goes a photo at a time.

    Likeness to the pictures is worked out for pieces of faces of at most 8 M numbers, never as a matrix of every face
    by every person, so what the step holds doesn't grow with the people named.

    `face_names(photo, n, person, score)` holds the faces with a name: `person` is the `people.person_id` they went to,
    merges followed then; `score` is the likeness search reports and `--min-person` compares:
    - 1 for a confirmed face;
    - for a face that kept the name that reached it and has links, its strongest link to a face with that name, at
      least 0.65 (not its likeness to a picture, which can be higher);
    - for any other (one no name reached, a face most like a picture without a link, one that took its next best in a
      photo), its likeness to the person's nearest reference picture.

    Faces under 0.46 have no name, so a lower `--min-person` finds no more. `meta` holds `names` (the face model they are of) and `names_inputs`, a fingerprint of the named
    people and their merges, the reference pictures with their vectors, the confirmed faces, and the dates and sizes
    (by which confirmed faces are placed) of the photos with faces that a build keeps: hiding or deleting one changes
    it. The step names only the faces of those photos, read in the same transaction as the fingerprint. Faces that change when a photo is looked at again (found, gone or moved) remove its names and
    that fingerprint; the same faces, or none again, change nothing. A build names again only when
    the fingerprint differs, and `status` says `faces.names_due` then, which the app counts as work for a build of its
    own (as it does `faces.crops`), after its steps that fetch: those run with `--no-names`, as each can find more
    faces. It looks again when a sync's people pass or its faces pass ends. Measured on faces confirmed by hand in a real library, with a fifth of them hidden
    at a time: wrong names 24% → 2%, none 15% → 9%, a person twice in a photo 3.8% → 0. Windows of 3, 6 and 12
    months gave the same within a point or two; links of 0.6 named one of two siblings twice in 7% to 9% of their
    photos. For about 300,000 faces the step took 1 to 2.5 minutes of one core, a fast or a slow one of a busy desktop,
    and a build under 1 GB; the time grows with the faces in a window, and with the people named whose names spread.
    That is a naming from nothing; one after a build that added photos keeps the other faces' links, and took 7 to
    9 s of a fast core and 12 to 16 s of a slow one for 300,000 synthetic faces (`face_links` adds about a third to
    `index.db`). It
    uses one core by choice: numpy's OpenBLAS would split each small product over all of them, where its threads mostly
    wait for each other (46 CPU-minutes on 24 threads, and slower, #821), so the worker sets `OPENBLAS_NUM_THREADS=1`
    before numpy loads. The models run in ONNX Runtime, which has threads of its own: one for each core to describe
    photos, but without a GPU at most four for text and faces, whose small models gain nothing from more (#840). The
    threads of every model, also on a GPU, sleep while they wait rather than spin, which on a busy machine only took
    CPU time from the app and from each other. The
    `start` and `progress` events of naming (`stage` `names`, in steps: link pieces, then rounds) let the app stop it,
    as any stage, for the battery's sake.
  - *Privacy:* the vectors exist only in `index.db`. Only people named in iCloud can be searched for;
    nothing groups or names the faces of others.
- **What is in it:** `icloud` photos and videos that are neither hidden nor deleted and have a
  cached thumbnail or preview. Each `build` first removes those that no longer qualify. Results
  can still include a photo hidden or deleted since the last build, so callers filter them
  against the catalog.
- **Removal:** removing the library, or replacing it with another account's, deletes `index.db`
  with the cached photos. Signing out alone keeps both.
- **Interruption:** each batch is one transaction, so a build can be killed at any moment and
  the next continues. So does the download of a model, from the `.part` file the last try left (HTTP `Range`), if the
  server states the length that is missing; any other answer leaves that file as it is. The checksum is of the whole file: if it
  is wrong after going on, the same run downloads the file once more from its beginning. A `.part` that fails it is deleted, and so is one
  that filled the disk. Stop it with SIGINT or SIGTERM; uv passes both on, but SIGKILL to uv
  leaves the worker running.

| Command | Prints with `--json` (`build`: `--json-progress`) |
|---|---|
| `build [--limit N] [--batch B] [--cpu] [--gentle] [--photo ID]... [--no-names]` | One event per line, `event` being `download` (`done_bytes`, `total_bytes`), `gpu_runtime_download`, `warning` (`code`, `message`), `start` (`stage`: `images`, `text` or `faces`, `total`, `provider`, `again`: how many of `total` were looked at before and now have a better image; `text` can come twice, for the chosen photos and, last, for the others: `total` is then how many are left by what the catalog says is cached, so at most, and this build may read only some), `progress` (`stage`, `done`, `total`, `rate`, `provider`; with `last` where a stage ends before its `total`) and last `done` (`indexed`, `sharpened`, `failed`, `removed`, `skipped_no_image`, `pending`, `provider`, `seconds`). `indexed` counts new and edited photos, `sharpened` those embedded again from their thumbnail. `failed` counts unreadable images: new and edited photos stay `pending`, the others keep the vector they have. `provider` is `cuda`, `cpu`, or null when nothing needed embedding. `done.text` has the same for text: `read` and `failed` in this run, `later` (those of `failed` that weren't damaged, e.g. for want of memory: the next build tries them again), `skipped`, `waiting`, `others`, `needs_larger`, `no_image` and `thumbnail_only` in the whole index, as in `status` but only of photos with a row in `ocr` (a photo can be in both `failed` and `waiting`), `provider`, `seconds`, and `more`: its time for the `others` was over before all were read, and it got somewhere, so another build will too. False when none of them could be read: starting another one right away would do nothing. While it is true, `others` and `waiting` are at most, as `total` is. `done.faces`: photos `read`, `failed` and `later` and faces `found` in this run, photos `waiting` and `needs_larger` in the whole index as in `status`, `provider`, `seconds`. `needs_thumbnail`: preview-embedded photos and videos needing a thumbnail beyond `faces.needs_larger` (#644). `done.names`: the faces `named` and those `confirmed` in Apple Photos that were placed on one, `seconds`; null when the [names](#names-679) were current, and always with `--photo` or `--no-names`: `chitra index --fetch` and `--fetch-thumbnails` build with `--no-names` and run `name` once they are done (the app's steps pass `--no-names` to them, and name in a build when no fetching is left). The flag says that more builds follow, and leaves out all that comes last: the names and the text of the `others`. `--limit` applies to each stage. `--photo` (repeatable) only looks at these photos again: it embeds those in the index that have a thumbnail now and a vector not made from one, then reads the text (only of chosen photos) and finds the faces where a file large enough or a better one is cached now. It indexes those of them that aren't in the index yet and have an image now (#650: the first image of a photo synced without the window is often the thumbnail downloaded for its faces); without the model, which it doesn't download, it embeds nothing. Every number in its `done` is of these photos, not of the whole index |
| `name` | The [names](#names-679), if what they are named from changed, at a lower priority as `build`: `start` and `progress` (`stage` `names`), then `done` with `names` as in `build` |
| `status` | One object: `index` (`ok`, `missing`, `mismatch`), `indexed`, `pending`, `no_image`, `sharper` (those of `indexed` that the next `build` embeds again: their thumbnail is cached now, and the vector isn't known to be from one), `needs_thumbnail` (preview-embedded photos and videos without a cached thumbnail that aren't already counted in `faces.needs_larger`, #644), `index_bytes`, `model`, `revision`, `model_downloaded`, `missing_bytes` (still to download: `model`, and `face_model` for faces), `provider`, `provider_reason`, `gpu_runtime_downloaded` (a GPU can be used and its software starts without the network), `text_model` and `text`: `read` (chosen or not), `skipped` (not chosen, and without a thumbnail or larger image to read: nothing to do now), `failed`, `waiting` (not looked at yet, or by an older model; of those not chosen only the ones that a `build` can read), `others` (those of `waiting` not chosen), `needs_larger` (those of `waiting` chosen for their text with nothing larger than a preview cached), `no_image` (screenshots and photos already chosen for their text that have no image of any size, as `done.text` counts them; not in `waiting`) and `thumbnail_only` (those of `read` that were chosen and that a medium could improve; not those whose medium turned out damaged), `larger_here` (those of `thumbnail_only` with a larger image cached since: the next `build` reads it); `face_model` and `faces`: the photos `read`, `failed` and `waiting` (not looked at yet, or by an older model), `needs_larger` (those of `waiting` with no thumbnail or larger image cached, a preview or nothing: a thumbnail can always be downloaded, so faces have no `no_image`), `found`, the faces in those `read`, `crops`, the reference pictures of people with a name that a build has yet to look at, and `names_due`: whether the next `build` names the faces again; `covers_due`: whether it has [covers](#covers-843) to score, all of them again or those that a stopped build left |
| `embed --text T` | `{"model", "revision", "vector"}`: the description's vector as `embeddings` stores those of photos, in base64. It needs the model, not the index |
| `embed --serve` | The same for each line `{"text": T}` it reads from standard input, one line each, in order. [Ends by itself](#the-description-helper-561) |
| `text [SOURCE:]ID...` | `[{"source", "id", "state", "rendition", "width", "height", "text"}]` in the order asked, `state` being `read`, `failed` or `waiting`, whether or not the photo was chosen, `rendition` being `medium`, `original` or `thumb`; null where there is nothing |
| `larger medium` | `[{"source", "id"}]`: photos whose text a medium size would help to read. First `needs_larger`, then `thumbnail_only`, each newest first. Cache it and run `build` again |
| `reader status`, `reader get`, `check` | See [the reader](#the-reader-994) |
| `larger thumb` | First photos needing a thumbnail to look for faces in (`faces.needs_larger`), then preview-embedded photos and videos without a cached thumbnail (`needs_thumbnail`, #644), each newest first. A `build --photo` of those downloaded also indexes or sharpens them |

Every command takes `--data-dir` and `--cache-dir`, which default to the app's folders. A
failure ends the JSON output with `{"error": {"code", "message"}}`, or prints the message to
stderr without the flag. Exit codes: 10 `model_missing`, 11 `index_missing`, 12
`index_mismatch`, 13 `download_failed`, 14 `locked` (another build is running), 15
`catalog_unavailable`, 17
`ocr_missing` (no text has been looked for yet: run `build`), 18 `faces_missing` (nor faces), 19 `checker_missing`, 20
`gpu_unavailable`, 21 `gpu_busy`, 22 `no_space` and 23 `self_check_failed` ([the reader's](#the-reader-994)), 64 `usage`, 70
`internal`, 130 `cancelled`. uv exits with 1 or 2, and no JSON, when it can't start the script.

`chitra index` builds again while `done.text.more` is true, unless it has `--limit` or `--once`, the app's internal flag: with `--json`
there is a `done` for each build, else one summary of those after the first, also when one of them fails or is stopped. Once a build of the run had to do without the GPU (a `warning` with the code `gpu_runtime`), those after it get `--cpu`. The build a fetch begins with has `--no-names` and leaves the `others` out, so after the fetch it builds again if any wait, or if thumbnails came. All of that
comes after the downloads. With `--limit`, too, but once and with the same limit, and only if the first build stayed below it.

`chitra index --fetch --json` and `--fetch-thumbnails` add their own events after the first build's `done`, each with
`size`, `medium` or `thumb`: `start` (`stage`: `fetch`, `total`), `progress` (`stage`, `done`, `total`,
`failed`) after each batch and within one after each download (`medium`) or every 10 (`thumb`), and last
`fetch_done` (`outcome`, `requested`, `fetched`, `failed`, `sharpened`, `read`, `faces_read`, `faces_found`, `remaining`, `failures`:
`[{"id", "reason"}]`). Between those come the `start` and `progress` of the builds that look at each batch (`images`, `text`, `faces`), and before the last `fetch_done` those of naming the faces (`names`), which `name` does once at the end, and those of the builds that read the rest. `requested` counts downloads that ended, `read` and `faces_read` the photos read and
looked at since, and `remaining` is what `larger` would still list, had the library not changed meanwhile: those it listed, less those looked at since that need no larger image any more. With both flags `medium` comes first, and
`thumb` follows only if its `outcome` is `done`. `outcome` is `done`, `offline` (nothing can be
downloaded now, signed out included), `not_shareable` ([the library's folder can't be shared](cli-and-mcp.md#downloads-for-the-commands-500-619), so
nothing can download), both with a `reason`, or `timed_out` (no download ended for 5 minutes); the exit code is 0 for all of them, as the index
is built. A worker that fails or is stopped ends the output with its `error` and exit code.

`tests/test_index.py` and `tests/test_index_faces.py` cover all of this with stand-in models; `tests/test_index_batches.py` builds
seeded random libraries both whole and in batches of named photos (`--photo`) and compares every row and count. `tests/test_index_model.py`
runs the real ones over the CC0 pack, rendered text and painted portraits (`fixtures/portraits`), and says how; it is not part of the suite.

## The description helper (#561)

Starting Python and loading the text model takes most of a search by description; the vector itself takes a twentieth
of a second. So `DescriptionHelper` (`src/workerhelper.*`) keeps one `embed --serve` for the next descriptions. The
search field has one, and so has `chitra mcp`. `chitra search` is over after one search and runs `embed --text`.
Its life, one question at a time and what happens when it breaks are the rules of its base class, `WorkerHelper`, so of
[the checker's helper](#who-asks-it) too. **Memory** is about this one alone: the reader [takes far more](#the-reader-994), most of it on the GPU.

- **Its life:** the first description starts it, never the app's start or another kind of search. It ends when no
  description comes for 90 seconds (`SERVE_IDLE_SECONDS`), a wait in `select()` that takes no CPU time. It also ends when its input
  closes, which the kernel sees to however the app ends: a SIGKILL too, and also through `uv`, whose child it is.
  Should it hang by then, and not look, a thread that waits for the other end of its output to close ends it.
  Quitting kills it with its process group; it has nothing to lose. One that hangs without a question, while its model loads say,
  is killed after 120 seconds (`kMostIdle`), and nobody is told: the next question starts another.
- **What it does:** a description in, its vector out. The app filters and ranks.
- **One at a time:** a newer description replaces the one that waits, and is sent when the answer to the one the helper has
  arrives (unless it is the same). Leaving a search doesn't stop the helper. The last 32 answers are remembered, so
  repeating a search, or paging through one, asks nothing.
- **When it breaks:** one that had answered before and dies or prints something else is replaced once, without the user noticing: it may
  have ended for want of descriptions just then. One that never answered is an error, with the same reasons as the other commands
  have. So is one that takes longer than 60 seconds, which is killed.
- **Memory:** 0.3 GB while it lives (1.0 GB for the moment the model loads), where onnxruntime's defaults hold 1.3 GB.
  The CPU computes in 32 bits, so each run makes a 32-bit copy of the 16-bit weights; without onnxruntime's memory
  arena that is given back after the run. The model's table of 256,000 token vectors, 70% of it, stays in the mapped
  file, of which only the rows of the words asked for are read. The vectors are the same to the last bit;
  `tests/test_index_model.py` compares them.

- <a id="covers-843"></a>**Covers (#843):** which photo stands for a year, month, day, place or map tile. The
  newest one was often a receipt, a screenshot or a blur. After the faces, `build` gives each row of `face_photos` four
  more columns, from what the index holds already: no other model, file or download, and the text model isn't loaded.
  - `look` is points as a cover: how much more the photo's vector is like a set of phrases for photos worth showing ("a
    family photo", "a scenic view on a trip") than like one for those that aren't ("a receipt", "a blurry photo", "a
    photo of the floor"), in units where one standard deviation in a real library is 75. A screenshot, or a photo likely
    to hold text (`ocr.state` other than `skipped`, whatever was read in it), loses 600: more than an edit adds, as receipts are often cropped.
    One that shows somebody undressed or a medical scene loses 3,000: more than all else can add. They are still the
    cover of a group with nothing else.
  - `place` is points for showing where it was taken (a landscape, a view, a landmark), -600 to 600. Only covers of
    places count it. A country's best photo is in one of its states, so on the shelf it would be that state's cover too:
    the country takes the best of the days that none of its states' covers is from, else its best other photo, and
    keeps the repeated one only if those are poor (#867).
  - `focus_x` and `focus_y` are the point to crop around, in percent of the picture: the middle of the box round the
    faces at least 0.7 times as high as the highest. In a library's covers the crop to the middle cut through the main
    face in 12% of square tiles and 19% of wide ones, this one in 1%. NULL without faces.
  - *The phrases* are in `tools/index/cover_directions.py`, which turns them into the five directions that the model's
    class holds as text (4 kB). They belong to the model: a test fails when it changes without them.
  - *When:* `look` is NULL until a photo is scored, again when its picture is embedded or looked at for faces again, and
    for all when meta `covers` (a hash of the model, directions, constants and text rule) changes. `status` says
    `covers_due` for that, and when a stopped build left photos it could have scored; the app counts it as work for a build. 300,000 photos take a few seconds. The columns are added to
    an older index in place. Videos have no row, so no score.
  - *The app* adds `look` to what the catalog knows (`coverScore`: a favorite 500, an edit 260, a Live Photo 180, a
    busy day up to 120), so a favorite is how a user picks a cover, and iCloud keeps it. Ties go to the newest. Without
    an index, or for a photo it hasn't scored, the catalog's facts decide alone. Albums keep the cover iCloud says. The
    cards of Years and Months show several photos, spread over months or days; one with a poor score (under -200) is
    among them only when there are too few others.
  - *Cost:* the shelf's first count reads the scores in the rows of `face_photos` it goes through for people anyway. A
    table of their own took 40 ms more at 300,000 photos. Places, Years and Months read them on a pool thread when
    opened and drop them when closed.

## The reader (#994)

A second model looks at a photo and a question together and says how likely the one answers the other, p(yes). It is far
surer than the vectors above, and far slower, so it is for the first results of a search. [`chitra search --check` and
the MCP server](#who-asks-it) ask it, and [the window](#the-check-in-the-window-994) with the setting `search.check`, which also
[gets it ready](#who-gets-it-ready). These are the worker's commands for it. `share/index/chitra_reader.py`, beside the worker, writes its file and runs
it; only `reader get` and `check` import that, so the other commands load nothing for it.

- **Model:** Qwen3-VL-Reranker-2B (Apache 2.0), `Reader` in the worker, pinned to a revision and checksums.
- **GPU only:** an NVIDIA GPU that `build` could use too, with 4.5 GB of memory in all. A processor takes seconds a photo, so
  the reader never falls back to it: whatever goes wrong with the GPU is an error. It was tried on one card, an RTX 4060 Ti.
- **Packages:** `READER_DEPENDENCIES`, a set of its own beside the GPU runtime of `build`, whose packages it shares in uv's
  cache: what it adds, for `onnx` and `tokenizers`, is a 15 MB download. `reader get` downloads them when needed. `check`
  restarts itself on them offline without looking first; with them gone from uv's cache, uv exits with 1 or 2 and no JSON.
- **Files,** all in `<data>/models/qwen3-vl-reranker-2b/`: **to remove the reader, delete that folder** (stop `reader get`
  and `check` first), as turning the switch in Preferences off does. There is no command for it. In `<revision>/` below it are `reader.onnx` and
  `reader.onnx.data` (2.26 GB), `tokenizer.json` and `ready.json`, and while it is being made `model.safetensors` (4.26 GB,
  `.part` while it downloads) and `making/`. `<data>/reader.lock` is held by a running `reader get`.
- **Its file is made here:** `reader get` downloads the published weights, writes the model as one ONNX file with 8-bit
  weights from them (about 10 seconds, 0.4 GB of memory), compares the checksums, and deletes the weights. The file is the
  same to the last bit on every computer: each step is exact or rounded as IEEE 754 says, and three sets of numpy, onnx and
  protobuf versions gave the same one. So its checksums are pinned (`Reader.made_files`), and another graph is another pin:
  after such a change everyone downloads the weights again. One matrix stays in 16 bits: in 8 it moves every p by 0.03.
- **Self-check:** the file being right says nothing of the GPU, its driver or the runtime. So `reader get` asks about a
  picture drawn in code, with one question that fits it and one that doesn't. Each answer has to be within 0.1 of the value
  recorded in `Reader.known`; another GPU or batch size moves a p by 0.05 at most.
- **`ready.json`** is written last, and nothing uses the reader without it. It names the graph (the checksums above) and the runtime
  (`READER_DEPENDENCIES`, and `EXCLUDE_NEWER`, which decides the CUDA libraries that come with them). If the worker expects others, the reader isn't ready: after a runtime update the next
  `reader get` only repeats the self-check. That it exists is thus not enough; `reader status` says `ready`.
- **Interruption:** the next `reader get` goes on with the rest of the download, or with the weights that are here, or with the
  self-check alone. After `self_check_failed` that means the same failure again, in seconds and without a download, until something is
  updated: whoever calls it by itself has to remember that it failed.
- **Which image:** the cached thumbnail, else the preview, at 400 tokens of 32 by 32 pixels at most. A photo without one that
  can be read, one that is hidden or deleted and an unknown ID are null.
- **p(yes)** is the model's own number, from 0 to 1, with 0.5 between no and yes. It is the same each time for the same photos in the
  same order; in a batch with others it can move by a few thousandths.
- **Time and memory,** on that card: 20 thumbnails take 0.85 s, and 2.1 s with the start of `check` and the loading. Eight go
  at a time, fewer if they or the question are large, as memory goes by the tokens of a batch (2,000 at most). Of a question over 256 tokens, some 200 words, only the start is asked: the largest pictures then go two at a time, and thumbnails four. onnxruntime may take 3 GB of the GPU, and gives
  back after each run what it doesn't keep the weights in, so between questions it holds 2.3 GB, and 1.4 GB of ordinary memory.
- **Beside a build:** it loads only with 3.5 GB of the GPU's memory free, and with 2 GB more while a build holds `index.lock`: a
  build that loses the GPU stays on the processor for its whole run. With less, `gpu_busy`. One that starts later
  has to do with what is left.

| Command | Prints with `--json` (`reader get`: `--json-progress`) |
|---|---|
| `reader status` | `{"usable", "reason", "ready", "missing_bytes", "runtime_downloaded"}`. `reason` says why this computer can't use it: `no_gpu`, `old_driver`, `old_gpu` (CUDA 13 doesn't support it), `gpu_memory` (too little in all), or null. `missing_bytes`: what is still to download of the model, without what an interrupted download left; the weights count again when `ready.json` names another graph. `runtime_downloaded`: its packages start without the network |
| `reader get` | Gets it ready, at a lower priority as `build`. Events as of `build`: `gpu_runtime_download`, `download`, `start` and `progress` (`stage` `reader`, in layers of the model, on the `provider` `cpu`), and last `done` with `self_check`, the two answers; null when it was ready. It first looks for room on the disk, 6.8 GB for all of it |
| `check --text T [SOURCE:]ID...` | `{"p": [0.93, null]}`, in the order asked |
| `check --serve` | The same for each line `{"text": T, "photos": [ID, ...]}` it reads from standard input. It loads the model at once, before the first line, and ends as [`embed --serve`](#the-description-helper-561) does: when its input closes, after 90 seconds without a line, with an error, or by SIGTERM |

| Error | Meaning |
|---|---|
| `checker_missing` | `reader get` has yet to run, or to finish, or its file is of another version |
| `gpu_unavailable` | No GPU it can use (`reader status` says why), or the GPU failed |
| `gpu_busy` | Too little of the GPU's memory is free now |
| `no_space` | `reader get`: the disk has too little room, or became full. The error has `needed_bytes`, too: how much must be free to go on |
| `self_check_failed` | `reader get`: the GPU gives wrong answers, or the file came out otherwise |
| `locked` | Another `reader get` is running |
| `download_failed` | `reader get`: the model or its packages. Run it again to go on |

`tests/test_index_reader.py` covers this with a stand-in for the model; `tests/test_index_model.py` makes and runs the real one from
weights that are on the disk already, and says how.

### Who asks it

`chitra search --text … --check` and `check` of the MCP `search` tool. `CheckHelper` (`src/workerhelper.*`) runs `check --serve`
by the rules of [the description helper](#the-description-helper-561), of which the two share all but the question and what
counts as an answer: one p or null for each photo asked about. An answer with a null isn't remembered, as that photo's
image may arrive. `WorkerHelper::startEarly()` loads the model before the first question is known, for the window; an error
it reports while no question waits is told with `failedUnasked()`.
`chitra mcp` keeps one for the next searches. `chitra search` has one for its single question, so that
a worker that hangs is given up on after 60 seconds, and all its processes end: `check` is a `uv` within a `uv`.

- **The order** is in `src/bestmatches.*`, pure functions of a list and what the reader says of its first 20 photos
  (`kCheckedPhotos`). Those with a p of 0.5 or more are confirmed and come first, by the sum of two places: in the
  list, and by p. On a tie the list decides. All others follow in the list's order, and none is left out.
- **Who calls it:** `readCatalog` in `src/clicatalog.cpp`, between two reads. `Catalog::match` gives the first 20 of the ranking,
  the helper is asked with no read of the catalog or the index open, and `Catalog::search` gets the answers by the photos' ids, puts
  the confirmed first and then cuts the page. So every page is of one order, and `Catalog` starts no process. Ranking twice
  is the price. A photo that comes or goes in between is not looked at, or not there and not counted. The second read looks
  for the checked photos among the first 40, so one still counts when new ones above it move it down. No place after those
  changes, so a page further down is read as it is without `--check`, and the 40 apart from it for the totals.
- **What is checked** is the search's own ranked list. Partial matches come after it as ever. With no result nothing is
  asked, so that is no error, also without the reader.
- **The answer:** `confirmed` is true or false for each photo the reader looked at. One without an image it can read
  has no `confirmed`, as the ones after the first 20. `checked_total` counts those it looked at
  and `confirmed_total` the confirmed of them, whatever the page.
- **When it can't answer** the search is an error that says what to do, never a list that looks checked.

### Who gets it ready

`ReaderJob` (`src/readerjob.*`) follows the setting `search.check`, off by default. It is made when Preferences opens or, with the
setting on, after the first catalog load; else nothing of it exists, and nothing is asked or looked for. Nothing is polled: the
one timer runs while the worker is asked.

- **It asks** `reader status` (offline, so nothing is downloaded) when it is made for the setting, when the switch is turned on, when a search
  gives up on checks, and each time Preferences opens unless the answer is known from a run. Opening Preferences tries nothing again
  that failed. After 120 s without an answer (`kAnswerWait`: a driver may hang, and a busy disk takes its time) the worker is killed, which counts as a failure.
  So does `reader get` after 15 minutes without a line (`kSilence`). Between two lines it may read 4.3 GB (what an interrupted download left, for
  its checksum) or the 2.3 GB of its file and CUDA's libraries (the self-check). The bound doesn't count while uv downloads those, which it says
  nothing of: from `gpu_runtime_download` to the next line, and before the first one when they are known to be missing.
- **uv can't start it offline** when its cache lacks the worker's software. Without an index that comes with the index. With one, uv's
  cache was cleaned: `reader get`, which isn't offline, brings it back and says what else is wrong.
- **It runs** `reader get` when the setting is on and the model isn't `ready`, or its packages have left uv's cache
  (`runtime_downloaded`), at nice 19 and idle I/O priority. Nothing waits for it, the index's runs included. As the app starts on
  a low battery (`AutoIndex::power`) it doesn't.
- **The row in Preferences** shows while the setting is on, or when `reader status` last said `usable` (`compatible`). Else there is none: another
  card or driver, no uv, no index's software yet, the demo, or nothing known. `search/check_compatible` in `settings.ini` keeps
  that answer, so that the row is there as Preferences opens, and the new answer corrects it. A question that failed or hung changes
  nothing about it. Someone whose card stopped being compatible still sees why, and can turn it off: then the row goes.
- **The line in Preferences** is its only message: nothing shows over the photos. Those from "Couldn’t download" on have a **Retry** button:
  it asks and runs again, forgets what is remembered, and deletes nothing.

| Line | When |
|---|---|
| none | It is off, unless asking failed |
| Needs … | It is on, and can't be used here |
| Available once your photos are indexed. | It is on, and the worker's software isn't here. Asked again when an index run of the app ends, or after the answer if that is still out |
| Downloading… %1 of %2 | `download`. Without numbers for `gpu_runtime_download`, which doesn't say how much it is, and after `locked`: another process is at it, and the next opening of Preferences asks again |
| Preparing… | It is on, and the worker is being asked, or makes its file and checks itself |
| Ready | `setChecking(true)`, which starts with no failed checks. Once it isn't ready any more, `false` |
| Couldn’t download. … / The graphics card is busy. … / The battery is low. … | `download_failed`, also when uv itself fails; `gpu_busy` in the self-check. The next start goes on |
| Not enough disk space: needs %1 free. | `no_space`, with its `needed_bytes`; without that, no number |
| Couldn’t set up checking on this graphics card. … | `self_check_failed`, or `gpu_unavailable` when `reader status`, asked once after it, still says usable. If not, its reason shows: a run that began without an answer may find that there is no such card |
| Checking stopped after it failed twice. | The search gave up (`SearchController::checkingStopped`), and the model is there all the same. If it isn't, because the folder was deleted by hand, it is downloaded again |
| Couldn’t set up checking. … | Everything else, such as a worker that is missing, crashed or hung |

- **Diagnostics** gets when a run starts, how long it took, and the worker's message when it failed. A usage recording has those lines too.
- **Of failures,** only `self_check_failed` is remembered, which would come again each time: `search/check_broken` in `settings.ini` holds the version and
  commit of that build, and that build doesn't run it again by itself. Another one does; Retry, and turning the setting off, forget it. All
  else is tried once at each start.
- **Off** kills the run (its whole process group) and ends the checker. Only the switch in Preferences also deletes the model's folder, and only
  once that is saved, or the next start would download it again: `config.toml` may be gone or half written for a moment, and an
  environment variable may be for one start, so then the files stay, and turning it on again finds them. If the folder is a link, only
  the link goes. Closing the app at once still deletes it: `~Backend` does what the save's callback no longer can. A deletion that failed isn't tried again.
- **Off and on again:** the job's pool has one thread. Off waits there until the worker it killed is gone (30 s at most; it may be about to take
  `reader.lock` and to write), then for that lock, and the deletion holds it. Only then is `reader status` asked, and after it `reader get` run. A
  `reader get` in a terminal keeps the lock: after 3 s the folder is left to it.
- **Quitting** kills the run at once. Nothing is lost: what was downloaded stays, and `reader get` removes half-made files. If the app is killed,
  the kernel tells uv, which tells the worker.
- **Never** in the demo, whose folder is temporary, nor in the bench. With `CHITRA_OFFLINE=1` it asks and never downloads
  (`Backend::Options::reader`).

## Reading the index (#559, #560)

`IndexReader` (`src/indexreader.*`) answers every search by content, for the search field, `chitra search` and the MCP
`search` tool, how many photos each person is in, for People and `chitra people --photos`, and `chitra stats` by or of a person. Nothing is started
unless there is a description to turn into a vector. It reads these tables and never creates or changes one:

- `meta`: the format version, model, revision, dimension and dtype must be those this build expects
  (constants in `indexreader.cpp`, compared with the worker's by `tests/test_index.py`); a row `ocr` says
  that text was read, one `faces` that faces were looked for. The answers are the worker's `index_missing`,
  `index_mismatch`, `ocr_missing` and `faces_missing`. That, and whether the people asked for can be found, is checked before the model is loaded, and `embed`'s model against it after.
- `ocr` and `ocr_text`: the photos with all the words, each at the start of a word, or `"together"` in
  quotes, ignoring case and accents. The text around the words is read only for the photos of the page that is printed.
  For a quoted phrase, or three different words or more, further queries find partial matches (#992,
  `IndexReader::TextPart`). They take the quotes away: each word between spaces that was in quotes is the start of a word like
  the others, or a whole word if it has under four letters and digits. One that the table's tokenizer splits (a date,
  "don't") stays together. `WordsApart` is the photos with all of those, without the exact ones, and `AllButOne`, for three or more, those that lack one.
  The latter halves the words: one half lacks a word and the other is whole, and so on. So it names each of n words about
  log n times, where a list of what is left without each word would name them n − 1 times: with 80 pasted words and 60,000
  synthetic texts that took 2.8 s, and this takes 0.2. `bm25()` counts each word of a photo once in either.
- `embeddings`: a photo's vector (`--like`), and the ranking by a vector. Scores compare within one search only: a good
  match of a description is around 0.1, a similar photo far higher.
- `ocr_text` again for a description (`--text`, not `--like`; #594): its words, split and folded by the table's own tokenizer, each once and
  without single letters, are looked up in the text of all photos, those of four characters or more also as the beginning of
  a word. A word weighs ln(photos / photos with it) and counts from 6, so common words never do; the photos are the rows of `embeddings`, or those of `ocr` while there are more of them (the vectors are being made again for another model). A
  photo's evidence is the sum of the weights of those in its text, and from 14 its score is the cosine + 0.01 ×
  (evidence − 14) + 0.0001, which may be more than any cosine. The least score to show applies to that. Every
  other photo keeps its cosine, and so do all while no text was read. It takes one lookup a word, which ends once the word is in too
  many photos to count; none is made when the words are too few to reach 14 together.
- `embeddings` again for a description (not `--like`; #595), so that a burst doesn't fill the first results. Two photos are of the same
  moment when they were taken at most 120 seconds apart and the cosine of their vectors is at least 0.91. Each photo
  is put in order by its score − 0.01 × the number of better ones of its moment, after what its text added. Its `score`, and the
  least score to show, stay about the photo alone, so nothing is left out for it, and the scores printed don't
  only go down. The best 300 are compared and put in order among themselves, whatever page is asked for; the others follow by
  score. A photo without a date is of no moment.
- `face_names`, when `meta` has `names` of the current face model: who is in which photo is looked up, one row a named
  face, and the score is the stored one. Someone merged since the build counts under whom they were merged into (`Catalog::people`
  gives the ids merged into each); someone named since has no faces until the next build, which the change starts by
  itself. Someone with a confirmed face but no usable reference picture can be found too.
  The [Info panel](ui-and-grid.md#key-c-performance-contracts-50000-scale) reads the rows of one photo with the boxes in `faces`, and shows nobody without `names`.
- Else `face_crops`, `face_photos` and `faces`: who is in which photo, by the rule under *A match* above. Who has a name,
  who is merged with whom and which pictures iCloud has of them comes from `Catalog::people`, and where a picture is cached from
  `CacheManager`. A row of `face_crops` counts while the cached file is the one it was made from, or that has left the
  cache. Only faces that the current model found count. They are read in order, one photo's at a time, and
  compared with the pictures of the wanted people first: most aren't alike enough to compare with everyone's.

A name is matched whole, ignoring case, or an id. With several names after one `--person`, any of those people will
do; repeated, all of them must be in the photo, whose score is that of the least sure one. A pet is refused
(`pets_not_supported`), as is a name iCloud doesn't have (`unknown_person`) and someone without a reference picture that
shows a face (`no_face_crops`) and no named face, or whose pictures no build has looked at yet (`face_crops_unread`).

`stats --by person` reads each face's name once (`countPeople`), or without names compares each face with everyone's pictures
once, however many people have a name, by the same rule and threshold as `--person`. A photo counts for each person in it, so groups can add up to more than
`total`. One with nobody found, or not looked at yet, is in the unnamed group. Someone in no photo, or without a usable
reference picture, has no group. `stats --person` first finds those photos, as `search` does, and counts only them.

The filters come first, so a search cannot find what they leave out: a photo without a location is in no place, and a
saved picture may carry the day it was saved. The first page for a description (`--text`, in MCP `text`) therefore says so, each
as `{"total", "best_score"}` and as a line on standard error, which the MCP server passes on (#663). Photos count from
`query::kMinDescriptionScore` (0.09, also the least the search field shows), or from the least score asked for if that is higher:

- `no_location`, with a place or a point: the photos without a location that the other filters allow. `--no-location`
  (`no_location` in MCP) lists them.
- `without_place_and_dates`, with a place, a point or dates, when no result reaches that score: the photos that the filters allow
  without those.

The first costs one more ranking, of the photos without a location; the second one more, of what the other filters allow, and only
when the search found nothing at that score.

One question is one read transaction, so a build that writes meanwhile changes nothing in it.
`Catalog::search` and `Catalog::match` apply all filters, and leave out hidden and deleted photos, **before** the
ranking: only what is left is scored, so results are exact however low they rank in the library, and `total`
counts all of them, though only those to be shown are kept in memory. A newer question stops one that is still being
answered, also while it waits for the index. Up to 10,000 photos are looked up by primary key. For more, the whole table is read in
order, one vector in memory at a time, on the thread that asked. Equal scores keep the order of the index.
`CHITRA_INDEX_MODEL` ("name revision dimension") names the tests' stand-in for the model, `CHITRA_INDEX_FACE_MODEL`
("name dimension threshold") that for the face models.

## Search in the app (#465)

The search field shows what it finds as a grid view (`activeView == "search"`), with the
selection, viewer, Info and export every view has. `SearchController` is created, and
`PhotoSearchField.qml` loaded, when the field is first used.

1. While the user types, `readSearch()` reads the text on every keystroke, in memory, into chips and a
   description, and says which parts have other meanings (`SearchReading`). The bar shows it (`SearchReading.qml`),
   and Enter runs it as it is.
   The names come from `Catalog::names`: people, albums of the library, cameras of visible photos, the countries and
   states with a visible photo in them, and the towns visible photos are named after (`asset_towns`, below). A thread of its own reads them when the field gets the keyboard, and again after a
   sync batch or a change of the albums, the counts or the language: at once while the field is typed in (the line follows), else
   when it is next used. A search that no line was shown for waits for them.
2. For a description, [a helper](#the-description-helper-561) that the first one starts gives the vector. It is a
   `QProcess` of the GUI process, which only writes to it and collects its output. Text in photos, people and a photo to be like start nothing.
   It is started from the GUI thread because the kernel's SIGTERM on the parent's death follows
   the thread that forked.
3. `Catalog::match`, on the search's own thread, finds the photos in [the index](#reading-the-index-559-560), and `CatalogLoader` reads them
   (`CatalogFilter.hits`, their keys in a `PhotoKeys`) as one complete first part. While the whole library in memory is
   the catalog's (`catalogSettled()`, the same rule as a date search's, and the catalog still at the
   [revision](catalog-and-cache.md#catalog-revision-migration-026) it was read at), a search that isn't ranked takes them from it on the
   loader's thread instead (`pickHits`, #862: 18 ms instead of 530 for 174,000 of 300,000 photos); if one of them isn't
   there, the catalog is read as before. Such a search counts as a read at that revision, so a sync that brings nothing
   doesn't read it again. Places, albums,
   kinds and cameras are `query::Filters`, as on the command line, but by id: the name was looked up while typing; a
   town by its name (`Filters::towns`), with the photos around it (#894, below). A file name (#929) is recognized by its
   shape (`fileNameOf()`), not looked up while typing. Every chip must
   match, but places and file names: a photo in any of them will do (#697), towns, countries and states alike. Without a description,
   quoted text or a person they need no index.
   Dates, favorites and one kind alone are a plain `CatalogFilter`, as a view's.
   A description with a place is matched once more on the same thread, with `noLocation` in place of the places and
   the rest asked the same way (so the count is what Show lists), and only counted (`SearchResult::unlocated`, the QML's `search.unlocated`): the line over the photos.
   `showUnlocated()` runs the search shown with one "No location" place chip (`SearchChip::kNoLocation`) for its
   places (#664).

   **Find Similar Photos** (#932) is a search with one `SearchChip::Similar`, the photo's source and id. It ranks like a
   description, by the vector the index has for the photo (`IndexReader::storedVector`), without the photo itself and with no
   least score, as `chitra search --like` does; so it starts no helper. The other chips filter it. A description ranks
   too, so a search that has both keeps the description (`SearchQuery::settled`). The shelf counts as if the chip weren't
   there, Backspace leaves no words for it, and it is no recent search, as the photo may be deleted.
   `Backend::canFindSimilar` decides whether a menu offers it from memory alone: a photo of the library, and an index file when the catalog was last
   read. One without a vector yet ends as `IndexProblem::NotIndexed`, and is searched for again when a build ends.

   A description is also checked there for a place that no photo is in (#914, `SearchResult::absentPlace`, the QML's
   `search.absentPlace`). `placeNamesIn` takes what may name one: all of the description, or what follows a place's
   preposition, by the rule a town is read by. A name that `SearchNames` has a place for has photos there.
   Of the others only a country, a group or a city of the map's largest size class is named, never a state or a smaller
   town, whose names are often words. The photos are asked first (`Catalog::absentPlaceCalled`): the names can be of
   before a sync. The search itself doesn't change. Over the photos shows one line: this, else the photos without a location, else the faces' note. That a check confirmed nothing
   comes before them all, and only the line with Show stays below it.

**The old photos stay until that first part arrives**: view, layout and photos switch in one turn.
Until then they are inert (`win.photosInert` in `Main.qml`, #911): a MouseArea over the grid takes the buttons but not the
wheel, and the shortcuts that act on photos go by `win.photoKeys`. The timeline still works, and a jump there ends the
search. After 200 ms `win.searchWait` rises from 0 to 1: one rectangle in the background color dims grid and timeline,
"Searching…" takes the count's place and the icon pulses. It is back at 0 in the turn the answer is shown. `running` stays true
when a search takes the place of one that runs, so nothing lights up in between. The current photo's ring shows only
while keys go to it (`win.ringShown`): not with the keyboard in the search, the shelf open or a search running.
A newer search, `Esc` or going anywhere else raises the
generation, so what still arrives is dropped. A failure shows as a search without photos and
`SearchState.qml` says why.

With a description or a photo to be like the snapshot is `ranked`: the best 200 in rank order, as one group without a
day, which the row model lays out dense and without the timeline ([a checked one](#the-check-in-the-window-994) has groups). `gridGranularity` reads
`all` for as long as it is shown; the user's own choice is untouched. Without one, the photos
go by date like any view.

**The shelf under the field** (#697, `SearchSuggestions`, made when the QML first reads `search.suggestions`) offers
people, places, years, the months and days of the date picker, and recent searches. `Catalog::shelf` counts them for the
chips in the field on a thread of its own, in one read of the photos (and one of the index for people), with the best
photo of each group for its picture ([covers](#covers-843)); other chips, or the shelf closing, stop it. It counts when the shelf opens and when
the chips change while it is open, and keeps the answer without chips until the catalog or the index changes. Such a
change (Backend tells it once for each sync batch) only marks the answer old: the open shelf keeps its lists, and the
next open shows them at once, counts once and reads the names of places again, and swaps in the new lists when both
are there (#738). People and places keep the order of the last answer
without chips (Q63); the first count with chips counts that too. The count also makes the date picker's timeline: months,
but a year or more without photos is one bar, and never more than `kMaxBars`, however far apart the dates are. The main
thread only builds the lists from the answer. Each count checks the pictures of the recent searches, dropping one hidden
or deleted since. Every search that found photos is kept in
`settings.ini` (`search/recents`, at most `kMaxRecents`): from one empty field to the next, one that only narrows the
one before (all its chips, no other place beside its places, and its description or a longer one) takes its place. While the shelf is open, `recents`
is the list as it was when it opened, without the search shown, so that no tile moves under the pointer; only
`forgetRecent` takes from it. The file is read and written on a thread of their own; a place in one is kept by its name
(`Regions::key`), as its id in the regions file may change when the file is built again, and a town (`SearchChip::kTown`)
by its name alone. Towns stay out of `places` and its count, as there can be thousands: the shelf passes the last
word typed to `typed`, and the first one for these chips counts the towns on the counting thread
(`ShelfPlaces::Towns`, with the whole library's for their order). `towns` then lists the few (`kMaxTowns`) with a word
that the typed word starts (folded as the shelf folds it, so `ott,` is no town's), in the whole library's order
(Q63); each key picks them out in well under a millisecond at 7,000 towns. Those of the last count stay until the next
one is here. A town with the name of a country or state of the library is labelled with its state, or its country
where the state has that name too ("Tokyo, Japan"), in the field's readings and on the shelf; its chip filters by the
name alone.

**Groups and typos** (#910). `Catalog::names` lists a group of regions (a continent, England) when one of its members has
photos, before the countries and states, so that `america` is first read as all of the Americas. The shelf keeps groups out
of `places`: `towns` starts with those the typed word finds, counted by adding up their members in the answer it has, without
a read. When a typed word of four letters or more begins no name at all, `guesses` has the closest three people, places and towns: one typo in
four to seven letters, two from eight (`nearWord()`). Towns that photos are only near come after those, if there is room: they
are counted later, and tiles don't move. They are only offered: the field never reads a word as a name it
doesn't match, and picking one takes the word.

**Towns** (#744). The info panel names a photo after the nearest city or town of the offline map within 90 km
(`Basemap::nearestPlaceName`), else its state or country. Nearest is by the edge of the town, which has a reach by its
people, so that a large city keeps its outer districts ([how](../../tools/basemap/README.md#which-city-a-photo-is-named-after)). Naming 300k photos takes about 3 s, too long for each read of
the names, so `TownNames` keeps each photo's town in `asset_towns` (migration 023): the city of `nearestPlaceName`
(`Basemap::nearestTownName`), or `''` where that is a state or country. It is derived data and may be emptied at any
time. A pass runs on a thread at nice 19 3 s after the catalog opens and after the last batch of a sync, on its own
connection: it names the library's photos with a location that have no row or have moved since theirs was named, read
once by the index of locations and named 2,000 to a transaction, and writes a name only while its photo is still where
it was named. The first pass of a run also drops the rows of photos that are gone or have no location now. A row is
keyed by the photo's `rowid` and holds the location it was named from; every read (`names`, the town filter, the shelf)
takes it only for a photo exactly there, so a moved photo is no town's until it is named again, and a rowid that SQLite
gives to another photo can't lend it a wrong town (a location has one town). `asset_towns_map` holds a hash of the
map's labels: another map empties the table first. Removing the library deletes it with the rest
(`clear_icloud_library`); a pass under way stops and names nothing more. In a library of 300k photos, 225k of them with
locations, the first pass takes about 5 s, one after a sync of a few photos about 0.2 s, and the first of a run with
nothing to name about 1.4 s. The towns add about 20 ms to the names (about 280 ms), nothing to the shelf's count when it
opens, and about 110 ms for the first word typed, off the GUI thread.

**Partial matches** (#992). `Catalog::find` asks for each part that the words have (`IndexReader::partialParts`) with the
same filters and order, and appends them as `Found::partial`: first every word apart, then all but one.
They are one group below the search's own photos (`kPartialDay`), in the way described next for the photos around a town,
which come after them and always match exactly. `Catalog::search`, for the command line and MCP, goes on with them where the page's exact ones end: each is
`partial`, `total` counts both and `partial_total` them alone.

**Photos around a town** (#894). `Catalog::find` is what the field asks: the photos `match` finds, and when every place
is a town, in the same read, the others within `kNearbyKm` (25 km) of a town's edge (`Filters::around`, by
`idx_assets_geo`; `Filters::notTowns` leaves out those named after the searched towns). A town chip is a name, which many
towns have: the ones meant are those the photos found are named after, or if none is found, any photo of the library.
For a description that is all photos of the other chips, not only the 200 best.
They are ordered by how far the town each is named after is from the closest searched one, then as the grid is; with
a description by its scores, with the same floor and at most 200 of their own. `matchByDate` for the photos of Solvang
takes 1 ms and `find` 4 ms in a library of 300k; for a city with 37,000 photos and 73,000 more around it, 35 and 210 ms.

**Groups below.** `SearchHits::below` lists the groups of a search in the order shown, and `CatalogSnapshot::below` has each
as a `DayGroup` after the search's own photos, with a day below 0 in place of a date: `kBestDay` and `kMoreDay` of
[a check](#the-check-in-the-window-994), `kPartialDay`, `kNearbyDay`, from -1 down, so days stay strictly decreasing. An empty one isn't there. A group has a heading
("Near Solvang", or "Nearby" for several towns) in every layout, also the dense one, which has no others. Its photos are in the search's order, not by
date, so months, the timeline's years, Go to Date and selecting a day leave the group out, and `findAsset` looks for one of them
in `belowByDate`. A search that finds only photos below is `ranked`: it has no days to show. The Years and Months
layouts show the town's own. The shelf's years and dates are of the town's own too, but its people are counted in both
parts, as both are on screen: a count for a city takes about 360 ms in place of 170, for Solvang 113 in place of 110.

The timeline has a last stop for each group below (`StopsBelow` in `TimelineRail.qml`, #915), and shows for one month when
there is one. `PhotoRowModel::groupsBelow` says what they are of. A ranking has no years, and stops only when it was checked
and has two groups or more. An `activeYear` below 0 in `Main.qml` is the group's day:
the view's top is there, or its focused photo is, as after a jump to a group too short to come to the top.
From Years and Months the stop opens the last tile layout.

A town that no photo is named after but some are near is a chip of its own (`SearchChip::kNearTown`), with the place and
reach of the town, also in the recent searches. `Catalog::names` finds them all, about 6,700 for 3,800 towns with photos,
in one pass over the map against the squares of 0.1° with photos in them; only where a square is partly near are its photos
compared. That adds about 150 ms to the names. `NearTowns` keeps them in two blocks of text. As many are also common words
(Sunset, Beach), such a town is never the first meaning of a word nor changes how the others are read: `readSearch` looks
for them last, among the words left. On the shelf they follow the towns with photos of their own, up to `kMaxTowns` in all, the
farthest reaching first. They are counted `kMaxNear` (8) at a time (`ShelfPlaces::Near`, about 40 ms, or 140 with a
person chosen) until those places are full, and at most the first `kMaxNearCounts` (64) that the word begins; tiles come
with each batch, behind those there. One with the name of another town
or place of the library says its state or country. The command line knows neither: its `--place` keeps its meaning.

A search is one step of the history however often it changes. One opened from a photo or
a person (`SearchController::open`: its people, its town, those similar to it) is a step of its own, also over results. The grid it began from is parked
(its snapshot, kept only while the search is open), so `Esc` puts it back at once on the same row
even at 300k photos, and then reads what the catalog reported meanwhile.

### The check in the window (#994)

`SearchController::setChecking()` turns it on, which [`ReaderJob`](#who-gets-it-ready) does once the model is ready. Off, as
it is by default, a search does nothing of this. On, a
description's ranked photos wait for [the reader](#the-reader-994) before they are shown:

1. The thread that prepares the description helper's command prepares the checker's too. `CheckHelper` starts with the search, so its
   model loads while the photos are found. If the checker can't be started the search goes on without.
2. What was found is held in `m_unchecked`, and the first 20 of its own photos are asked about. The photos of before stay on
   screen, under "Searching…", so nothing that is shown changes its order. Without a photo of its own nothing is
   asked: partial matches and photos around a town aren't checked.
3. The confirmed photos, in the order of `confirmedPlaces`, are the group **Best matches**, and the others **More matches**, as they
   were. The groups of every search follow. None confirmed: the list as it was found, and a line that says so
   (`SearchResult::confirmed` is 0). If no image of the 20 was here to look at, there is no line either (-1, as without a check).
   The bar's "Best 200 matches" is for a list without these two groups.

It waits for 6 seconds at most (`kCheckWait`, a single-shot timer that runs only then). After that, or when the check
fails, the list is shown as it was found, with no message, and Diagnostics gets "Search not checked after … ms: …"; a usage
recording has that line too, and one for each check that was answered. A newer search, `Esc`, leaving and closing end the
check with the search.

After two checks in a row without an answer (too slow, or failed), or at once if the reader isn't there, no search is checked
until Retry in Preferences, or the app restarts: `checkingStopped` tells [`ReaderJob`](#who-gets-it-ready). That the reader isn't there counts also when the checker says so before
it is asked anything ("Search not checked: …"). An answer starts the count again; a full GPU and a check that was dropped don't count.

A search that an index run has start over (`runAgain()`) does so at once if it waits for its check, so it waits for one. The same
search again asks the same question, which the helper remembers until the catalog or the index changes (`WorkerHelper::forget()`). Going back to a search, or a
sync, shows its result as it is, without another check.

## People in the app (#466)

People (`activeView == "people"`) shows who is named in iCloud Photos, most photos first. It is a
view of the backend without photos; `PeopleView.qml` is loaded on first use and gone again when the
user leaves for anything but one of the people.

- **Who and what they look like** comes from the catalog alone. `image://face/<crop>?<version>`
  (`FaceImageProvider`) reads the picture from the cache and cuts it to a circle on the engine's image
  thread. Someone without a usable picture gets an initial.
- **How many photos** comes from [the index](#reading-the-index-559-560), for the library that is chosen, counted on a
  thread of `PeopleController`; a newer question stops it. The first time, the view on screen stays until the answer is there. After that
  the last answer opens People at once, and it is asked for again: on opening, when the catalog's
  people change, and on window focus if there was a problem. No answer (no index yet)
  leaves the names without numbers, in the order of the alphabet, and a line that says what to run.
  While a run goes on, its own progress is the only line: People's count is of photos without videos, and two counts
  side by side don't add up. How many were looked at for faces shows only when nothing runs.
- **Opening someone** is a search with that person's chip, matched by id, so two people of one name
  stay apart. It says that the photos were found by likeness, or that the matches are unsure
  (`Matches::weakPeople`). `Esc` returns to People with the same person focused, from memory, and counts again
  if the library or the people changed meanwhile.

Nothing about people is written: names, merges and pictures are changed in iCloud Photos.

## Keeping the index up to date (#481)

`AutoIndex` (`src/autoindex.*`) runs `IndexJob`, below, until no photo waits, unless `search.index` is `manual`. There is no
timer: it looks when the first photos are on screen, when a sync ends, when the sidecar has fetched the reference
pictures of people after one, when previews were prepared, when iCloud can be
reached again, and once when the first thumbnail arrives on a computer without any.

- **Looking is cheap and off the GUI thread.** A hash of the app's version and commit (another build may look at the same photos in another way), whether `index.db` exists, the newest
  asset, each zone's sync token, the number of cached thumbnails and previews, and who has a name and which reference pictures of
  them are cached is compared with the one kept in
  `settings.ini` (`index/settled`) when nothing was left. While a photo waits for a larger image, the number of those counts too: the
  user may have opened it. That takes about 90 ms for 300k photos, at the lowest priority. The worker is asked for its
  `status` only when they differ, or when photos were left waiting because less
  was allowed then (`index/settled_level`: iCloud offline, no room for larger images).
  Search and People finding no usable index asks for one more look per start.
- **Steps**: photos on this computer, then at most 5,000 thumbnails for faces, then at most 500 larger images for text,
  each followed by another look and `status`: photos that arrived meanwhile are looked at, too. A download step that
  ended normally but gave the index nothing (iCloud has no such image, the cache dropped it, or the library's folder can't be shared) isn't repeated for an
  hour or until the next start: a time compared the next time it looks. Nothing is remembered as done that wasn't: a
  dropped connection only ends the pass, and the next one goes on.
- **The text of photos not chosen for it comes last (#993)**, like naming the faces: with something to download, that goes first
  (`onlyLast` in the plan). Then one build follows the other, each with its two minutes of them and each after another look and
  `status`, so new photos and downloads go in between. That ends when none are left, or when a build got no further with them
  (`done.text.more`): then, as with any photo that can't be read, not before something changes. What came up meanwhile, a sync
  that brought the connection back for one, counts after each. The steps have `--once`, else `chitra index` would go on by itself,
  as it does when started from the sheet: this may be stopped or have failed then, and do nothing after it.
  Once a step had to do without the GPU, those after it have `--cpu`, until this rests.
- **`waitingFor`** says why it rests although photos may wait (none here yet, iCloud offline, the setting, no room in the
  cache, downloads that didn't help, `chitra index` in a terminal), for Search, People and the iCloud menu. They offer
  what helps. It is kept with `index/settled` (`index/waiting`), so a start without iCloud needn't ask the worker for it.
- **Progress counts the library**, not the run: `IndexJob` adds what `status` said was looked at before. Photos looked at
  again count once, and a step with nothing but those (`again` in the worker's `start`) counts only them.
- **The sheet comes first.** While its plan is open or its run goes on, this waits, and looks again after either.
- **It holds** after Stop (also of the sheet's run) and after a failure until the next start (or Continue / Retry), and on a low battery
  until the next look.
- **On battery it goes on gently (#841)**: with less than 20% left it rests, else its steps have `--gentle`: without a GPU every model
  then runs on two threads that don't spin. On a laptop with two cores (four threads), measured at its battery, describing a photo
  took 16 J with two threads, 21 J with one, which keeps the computer awake for longer, and 16 J with all, no faster than two. On 24
  threads, two take less than half the CPU time for a photo that all do. With a GPU it changes only
  the prompts that choose what to read for text, which always run on the CPU. The power supply
  (`/sys/class/power_supply`) is read as part of the look. While a step runs, its progress has it read again, at most every 30 seconds. On a low
  battery the step is stopped, unless the user chose Continue; plugged in or unplugged since, it is stopped and the pass goes on at the
  other speed, without resting in between, as a run without the window ends when it rests. That waits while the speed makes no
  difference: during a download (that of the search files would start over), on a GPU, and while the faces are named. Of several batteries the fullest counts,
  and an unknown charge is a low one. An index
  found missing by a search overrides what was remembered, not the battery. A removal of the library cancels all of it. `IndexJob` runs it at nice 19 and
  idle I/O priority, which the worker inherits.
- **The cache limit stays in charge.** With `--make-way`, an internal flag only these runs pass, `chitra index --fetch` asks for the
  larger images with `make_way`. The sidecar, which knows what every client asked for, records each with a last-access time long
  past in the same write that adds it to the cache, so eviction takes them before anything the user opened, however the run
  ends; one the user ever asked for, before or after, is theirs. They are only
  fetched while the cache has 250 MB for large images that the user's don't use: a batch has to stay until it was read.
  Thumbnails are fetched as far as they don't take that room from the user's images; once they fill their own share
  (`cachelimit.h`), new ones only replace those of the oldest photos.
- **After the window has closed (#641)** a process of its own goes on: `chitra index-after-close`, an internal command
  (`src/indexafterclose.*`) that runs an `AutoIndex` with another host until that rests, and ends. `~Backend` starts it once the
  app's own run is gone, when `leavesWork()` says that this run would go on now: not after Stop or a failure, on a low battery, during a
  removal, or before the notice about the first download was shown. `allowed()` reads `icloud.work_after_close`, `search.index` and the pause from
  disk at that moment, and again in the new process. What the app knows from its session the host has from elsewhere:
  whether iCloud can be asked is the absence of `sign-in-needed` (and the first download that finds no session ends them all), and
  the cache limit is measured once per step. `index/settled` in `settings.ini` is shared, so neither repeats what the other finished;
  a step that starts removes it, as it may be interrupted.
  - It holds a record lock (`fcntl`) on `index-after-close.lock` and writes there how far it is. The kernel names the holder (`F_GETLK`), so
    `chitra stop` and a starting app send SIGTERM through a pidfd and wait on that until the process is gone, at most the 3 s
    `IndexJob` gives its worker and what killing it takes. The app quits only when the new process holds the lock (it says so on a socket,
    which takes about 0.1 s), so whoever comes next sees it.
  - **The app takes over**: `AutoIndex` ends such a run on its own thread as it is made, and again before each look, then goes on
    from what is done. The window doesn't wait for it, and there is no second run.
    A removal of the library waits for the same (`whenAlone()`), and a migration ends the run first (`CatalogDb::open`).
  - Nothing starts it but the app as it quits and [a command's sync](cli-and-mcp.md#reads-that-sync-621), and on a low battery or offline it ends instead of waiting. `CHITRA_POWER_SUPPLIES` names a stand-in for
    `/sys/class/power_supply` in tests.
- **Off** in tests (`Backend::Options::autoIndex`), with `CHITRA_OFFLINE=1`, in the bench and in the demo; the QA
  launchers set `CHITRA_SEARCH_INDEX=manual`.

## Setting up search in the app (#467)

With `search.index = "manual"`, or for a run the user continues:

`IndexJob` (`src/indexjob.*`, created on first use) runs **this same program as `chitra index --json`**, a
child process, so the build, the batches of downloads and the events are the
[command's](#image-index-435-445), and only one place knows them. With `--fetch` or `--fetch-thumbnails` the child is a
guest of the app's sidecar, as from a terminal, and that downloads.

1. A button opens `IndexSheet.qml`, which shows `IndexJob::plan`: the worker's `status`, asked offline so that asking
   downloads nothing. A missing model makes it a set-up, also with an index. If the worker's software isn't there it
   can't answer, and the plan has the most it can come to (`atMost`, from the sizes in `indexworker.h`). The
   graphics card's software is listed unless `gpu_runtime_downloaded`. Offline, only what is on this computer is looked
   at, without `--fetch`.
2. Start starts the child. Each of its lines moves the status text in the iCloud menu; there is no timer.
   `SyncStatus.qml` puts all work under the cloud: attention, no connection and a pause first, then sync, uploads, this
   run and the sidecar's passes after a sync (`background_progress`). The first is the headline, the others are lines below. The arrows
   turn only for sync and uploads: turning keeps the window and the compositor drawing at the display's rate, too
   much for something that can take hours.
3. Stop, quitting and removing the library send SIGTERM, which `chitra index` passes on. The worker keeps what it wrote.
   The sidecar is asked to remove the library only once the child is gone, and none starts before that is done: it would
   make `index.db` anew. Quitting, then or during any run, waits for the child, 3 seconds at most, then kills it and its worker; the window is gone by then.
4. When it ends, a search that shows no photos runs again, one that is still running does once it has ended, and People on
   screen counts again.

The worker only reads the catalog, so it may run during a sync. `index.lock` keeps a second build out,
also one in a terminal; the app then says so.
