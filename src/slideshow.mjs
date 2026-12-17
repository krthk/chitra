// What the slideshow (SlideshowView.qml) does next, as one function of its state and an
// event, so every rule lives in one place and tests can drive it without a window or time.
//
// The state is the photo on screen (key and display URL, which carries its revision), the
// photo wanted next (its index in the viewer's list, and whether it is loading, ready,
// failed or not read from the catalog yet), whether it should appear as soon as it is
// ready, and whether the slideshow is paused. The view owns the images, the timer and the
// fade, and does what the returned actions say.
//
// ctx: { viewerIndex, total, assetAt(index) -> { key, url } or null while the row hasn't
// loaded }.
// Events: start, ready {key, url}, failed {key, url}, faded, timer, arrow {dir}, space,
// catalog (rows arrived, the catalog changed, or the viewer moved).
// Actions: { load, index, key, url }, { show, index }, { timer: true|false },
// { stop: notice }.

// A long run of photos that can't load is searched this many at a time, one run per
// interval, so a large view of photos not on disk costs a little at a time.
export const searchBatch = 50

export function initial() {
    return {
        shownKey: "", shownUrl: "",
        wanted: -1, wantedKey: "", wantedUrl: "",
        status: "none", // loading, ready, failed, rows (not read yet), none
        dir: 1,
        failures: 0, // photos that failed since the last one shown
        resumeFrom: -1, // where a search parked until the next interval picks up
        // Show the wanted photo as soon as it is ready: false, "auto" (the interval
        // passed) or "arrow" (a key asked for it: an arrow, or Shift+S).
        due: false,
        paused: false,
        fading: false
    }
}

function wrap(index, total) {
    return total > 0 ? ((index % total) + total) % total : -1
}

function want(s, index, dir, ctx, out) {
    s.dir = dir
    s.wanted = wrap(index, ctx.total)
    if (s.wanted < 0) {
        out.push({ stop: "" })
        return
    }
    const asset = ctx.assetAt(s.wanted)
    if (!asset) {
        s.wantedKey = ""
        s.wantedUrl = ""
        s.status = "rows"
        return
    }
    if (asset.key === s.shownKey && asset.url === s.shownUrl) {
        // Already on screen (a view of one photo, a step taken back, or a search that came
        // round to it): nothing to load. It stays a whole interval, then playback looks on.
        s.wanted = -1
        s.wantedKey = ""
        s.wantedUrl = ""
        s.status = "none"
        s.due = false
        s.failures = 0
        if (!s.paused && !out.some(a => a.timer === true))
            out.push({ timer: true })
        return
    }
    s.wantedKey = asset.key
    s.wantedUrl = asset.url
    s.status = "loading"
    out.push({ load: true, index: s.wanted, key: asset.key, url: asset.url })
}

function park(s, from, ctx, out) {
    s.wanted = -1
    s.status = "none"
    s.resumeFrom = wrap(from, ctx.total)
    if (!s.paused)
        out.push({ timer: true })
}

function showIfDue(s, ctx, out) {
    if (!s.due || s.fading || s.status !== "ready")
        return
    const asset = ctx.assetAt(s.wanted)
    if (!asset || asset.key !== s.wantedKey || asset.url !== s.wantedUrl) {
        want(s, s.wanted, s.dir, ctx, out) // the catalog changed under it: what is there now
        return
    }
    s.due = false
    s.failures = 0
    s.shownKey = s.wantedKey
    s.shownUrl = s.wantedUrl
    s.fading = true
    out.push({ show: true, index: s.wanted })
    s.wanted = -1
    s.status = "none"
}

// The photo on screen, if a sync hasn't removed or changed it.
function shownStillThere(s, ctx) {
    const current = s.shownKey === "" ? null : ctx.assetAt(ctx.viewerIndex)
    return current !== null && current.key === s.shownKey && current.url === s.shownUrl
}

// A sync removed or changed the photo on screen: show what the viewer is on now, for a
// whole interval. Returns whether it did.
function replaceShown(s, ctx, out) {
    if (s.shownKey === "" || s.fading || shownStillThere(s, ctx) || !ctx.assetAt(ctx.viewerIndex))
        return false
    const current = ctx.assetAt(ctx.viewerIndex)
    if (s.status !== "none" && s.wanted === ctx.viewerIndex && s.wantedUrl === current.url)
        return true // already on its way
    out.push({ timer: false })
    s.failures = 0
    s.due = "auto"
    want(s, ctx.viewerIndex, 1, ctx, out)
    return true
}

function matches(s, ev) {
    return s.status === "loading" && ev.key === s.wantedKey && ev.url === s.wantedUrl
}

// Returns { state, actions }; the state passed in is left as it was.
export function next(state, ev, ctx) {
    const s = Object.assign({}, state)
    const out = []
    switch (ev.type) {
    case "start":
        s.due = "arrow" // Shift+S asked for this photo, like an arrow
        want(s, ctx.viewerIndex, 1, ctx, out)
        break
    case "ready":
        if (matches(s, ev)) {
            s.status = "ready"
            showIfDue(s, ctx, out)
        }
        break
    case "failed": {
        if (!matches(s, ev))
            break
        s.status = "failed"
        s.failures += 1
        // Every photo but the one on screen, if it is still in the view.
        const others = ctx.total - (shownStillThere(s, ctx) ? 1 : 0)
        if (s.failures >= others) {
            if (!shownStillThere(s, ctx)) {
                out.push({ stop: "nothing" })
            } else {
                // Only the photo on screen can be shown: keep it, and look again from it
                // at the next interval, so a photo that comes back is found.
                s.failures = 0
                park(s, ctx.viewerIndex + s.dir, ctx, out)
            }
        } else if (s.failures % searchBatch === 0) {
            // With nothing on screen yet, a batch that all failed ends the slideshow rather
            // than leave the screen black through a long search (offline, in a big library
            // with few photos on disk). With a photo on screen, the search goes on a batch
            // per interval.
            if (s.shownKey === "")
                out.push({ stop: "nothing" })
            else
                park(s, s.wanted + s.dir, ctx, out)
        } else {
            want(s, s.wanted + s.dir, s.dir, ctx, out)
        }
        break
    }
    case "faded":
        s.fading = false
        if (replaceShown(s, ctx, out)) // removed or changed while it faded in
            break
        if (!s.paused)
            out.push({ timer: true })
        want(s, ctx.viewerIndex + 1, 1, ctx, out)
        break
    case "timer":
        if (s.fading)
            break // the end of the fade starts the interval again
        s.due = "auto"
        if (s.wanted < 0) {
            // On from where a search parked, or else from the photo on screen.
            const resume = s.resumeFrom >= 0
            const from = resume ? s.resumeFrom : ctx.viewerIndex + 1
            s.resumeFrom = -1
            want(s, from, resume ? s.dir : 1, ctx, out)
        } else {
            showIfDue(s, ctx, out)
        }
        break
    case "arrow": {
        // Pressed again before the photo asked for appeared: on from that one, either way,
        // so a slow download can be stepped past and a step taken back. A photo already due
        // because the interval passed is the one this press asks for; one only read ahead
        // isn't due yet.
        let from = ctx.viewerIndex
        if (s.wanted >= 0 && s.due === "arrow")
            from = s.wanted
        else if (s.wanted >= 0 && s.dir === ev.dir && s.due === "auto")
            from = s.wanted - ev.dir
        else if (s.wanted < 0 && s.resumeFrom >= 0 && s.dir === ev.dir)
            from = s.resumeFrom - ev.dir // on past the unreadable photos a search parked after
        s.resumeFrom = -1
        out.push({ timer: false })
        s.failures = 0
        s.due = "arrow"
        want(s, from + ev.dir, ev.dir, ctx, out)
        break
    }
    case "space":
        s.paused = !s.paused
        if (s.paused) {
            out.push({ timer: false })
            // The interval's advance waits too, but the first photo and a step asked for
            // with an arrow still appear.
            if (s.shownKey !== "" && s.due === "auto")
                s.due = false
        } else if (!s.fading) {
            out.push({ timer: true })
        }
        break
    case "catalog": {
        if (s.fading || replaceShown(s, ctx, out))
            break
        if (s.status === "rows") {
            want(s, s.wanted, s.dir, ctx, out)
        } else if (s.status === "loading" || s.status === "ready") {
            const asset = ctx.assetAt(s.wanted)
            if (asset && asset.key === s.wantedKey && asset.url !== s.wantedUrl)
                want(s, s.wanted, s.dir, ctx, out) // changed: its new revision
            else if (!asset || asset.key !== s.wantedKey)
                // Moved by a sync. The viewer follows photos by key, and so does the first
                // photo and the one read ahead; one asked for by an arrow keeps its place.
                want(s, s.shownKey === "" ? ctx.viewerIndex : s.due === "arrow" ? s.wanted : ctx.viewerIndex + 1,
                     s.dir, ctx, out)
        }
        break
    }
    }
    return { state: s, actions: out }
}
