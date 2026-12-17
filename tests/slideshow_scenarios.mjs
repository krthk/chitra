// Scenarios for slideshow.mjs, run by chitra_tests (slideshowDecidesEachEventFromItsState):
// each is a view of photos, events in order, and the actions that must follow. Returns one
// line per broken expectation.
export function run(L) {
    const problems = []
    // A view of photos by key; a null entry is a row not read yet. Revision r changes
    // a photo's display URL.
    function scenario(name, keys) {
        const view = { keys: keys.slice(), rev: {}, viewerIndex: 0 }
        let s = L.initial()
        const ctx = () => ({
            viewerIndex: view.viewerIndex, total: view.keys.length,
            assetAt: i => view.keys[i] === null ? null
                : { key: view.keys[i], url: "display/" + view.keys[i] + "?r=" + (view.rev[view.keys[i]] || 0) }
        })
        const urlOf = k => "display/" + k + "?r=" + (view.rev[k] || 0)
        // Sends an event; applies "show" to the viewer like the view does; returns
        // the actions, written short: load:k, show:k, timer:on/off, stop:x.
        function ev(e) {
            const r = L.next(s, e, ctx())
            s = r.state
            return r.actions.map(a => {
                if (a.load) return "load:" + a.key
                if (a.show) { view.viewerIndex = a.index; return "show:" + view.keys[a.index] }
                if (a.timer !== undefined) return "timer:" + (a.timer ? "on" : "off")
                return "stop:" + a.stop
            }).join(" ")
        }
        const ready = k => ev({ type: "ready", key: k, url: urlOf(k) })
        const failed = k => ev({ type: "failed", key: k, url: urlOf(k) })
        function expect(got, want, what) {
            if (got !== want)
                problems.push(name + ": " + what + ": got '" + got + "', want '" + want + "'")
        }
        return { view, ev, ready, failed, expect, state: () => s }
    }

    // Starts on the viewer's photo; shows nothing half-loaded; reads the next ahead.
    let t = scenario("plays", ["a", "b", "c"])
    t.expect(t.ev({ type: "start" }), "load:a", "start")
    t.expect(t.ready("a"), "show:a", "first ready")
    t.expect(t.ev({ type: "faded" }), "timer:on load:b", "after the fade")
    t.expect(t.ev({ type: "timer" }), "", "interval before b is ready")
    t.expect(t.ready("b"), "show:b", "b ready once due")
    t.ev({ type: "faded" })
    t.expect(t.ready("c"), "", "read ahead isn't shown early")
    t.expect(t.ev({ type: "timer" }), "show:c", "interval with c ready")
    t.ev({ type: "faded" })
    t.expect(t.ready("a"), "", "wraps round")

    // Pausing before the first photo is ready still shows it.
    t = scenario("pause first", ["a", "b"])
    t.ev({ type: "start" })
    t.expect(t.ev({ type: "space" }), "timer:off", "pause")
    t.expect(t.ready("a"), "show:a", "first photo while paused")
    t.expect(t.ev({ type: "faded" }), "load:b", "no interval while paused")

    // Pausing while the next photo loads holds it until the interval after resuming.
    t = scenario("pause later", ["a", "b"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.ev({ type: "timer" })
    t.ev({ type: "space" })
    t.expect(t.ready("b"), "", "ready while paused")
    t.expect(t.ev({ type: "space" }), "timer:on", "resume")
    t.expect(t.ev({ type: "timer" }), "show:b", "next interval")

    // Arrows pressed again move on from the photo asked for, not the one shown; a
    // photo only read ahead isn't asked for.
    t = scenario("arrows", ["a", "b", "c", "d"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.expect(t.ev({ type: "arrow", dir: 1 }), "timer:off load:b", "first press")
    t.expect(t.ev({ type: "arrow", dir: 1 }), "timer:off load:c", "second press")
    t.expect(t.ready("b"), "", "the one passed")
    t.expect(t.ready("c"), "show:c", "the one asked for")
    t.ev({ type: "faded" })
    t.expect(t.ev({ type: "arrow", dir: -1 }), "timer:off load:b", "back from the shown one")

    // Failures with nothing on screen don't wait for intervals; a view where nothing
    // loads ends, and so does a first batch that all failed (offline, few on disk).
    const many = []
    for (let i = 0; i < 120; ++i) many.push("p" + i)
    t = scenario("nothing shown", many)
    t.ev({ type: "start" })
    for (let i = 0; i < L.searchBatch - 1; ++i)
        t.expect(t.failed("p" + i), "load:p" + (i + 1), "failure " + i)
    t.expect(t.failed("p" + (L.searchBatch - 1)), "stop:nothing", "a whole batch failed")

    t = scenario("nothing in a small view", ["a", "b", "c"])
    t.ev({ type: "start" })
    t.failed("a"); t.failed("b")
    t.expect(t.failed("c"), "stop:nothing", "every photo failed")

    // With a photo on screen, a long run of failures is searched a batch per interval;
    // when only that photo loads, it stays and the search starts again each interval.
    t = scenario("batches", many)
    t.ev({ type: "start" }); t.ready("p0"); t.ev({ type: "faded" })
    for (let i = 1; i < L.searchBatch; ++i)
        t.failed("p" + i)
    t.expect(t.failed("p" + L.searchBatch), "timer:on", "a batch failed")
    t.expect(t.ev({ type: "timer" }), "load:p" + (L.searchBatch + 1), "next batch")
    t = scenario("only one", ["a", "b"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.expect(t.failed("b"), "timer:on", "the other failed")
    t.expect(t.ev({ type: "timer" }), "load:b", "looks again")
    t.expect(t.ready("b"), "show:b", "it came back")

    // A row not read yet is waited for, not skipped.
    t = scenario("rows", ["a", null, "c"])
    t.ev({ type: "start" }); t.ready("a")
    t.expect(t.ev({ type: "faded" }), "timer:on", "next row not read")
    t.expect(t.ev({ type: "catalog" }), "", "still not read")
    t.view.keys[1] = "b"
    t.expect(t.ev({ type: "catalog" }), "load:b", "row arrived")

    // A sync removes the photo on screen: the viewer's new photo replaces it.
    t = scenario("removed", ["a", "b", "c"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" }); t.ready("b")
    t.view.keys.splice(0, 1)
    t.expect(t.ev({ type: "catalog" }), "timer:off load:b", "a removed")
    t.expect(t.ready("b"), "show:b", "b replaces it")
    // ... or changes it: the new revision replaces the old one.
    t.ev({ type: "faded" })
    t.view.rev["b"] = 1
    t.expect(t.ev({ type: "catalog" }), "timer:off load:b", "b changed")
    t.expect(t.ready("b"), "show:b", "new revision shown")

    // ... also while it fades in: once the fade ends.
    t = scenario("removed fading", ["a", "b", "c"])
    t.ev({ type: "start" }); t.ready("a")
    t.view.keys.splice(0, 1)
    t.expect(t.ev({ type: "catalog" }), "", "during the fade")
    t.expect(t.ev({ type: "faded" }), "timer:off load:b", "after the fade")
    t.expect(t.ready("b"), "show:b", "b replaces it")
    t.expect(t.ev({ type: "faded" }), "timer:on load:c", "b gets a whole interval")

    // A removed photo isn't one to fall back on: the rest are all tried.
    t = scenario("removed then failures", ["a", "b", "c"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.view.keys.splice(0, 1)
    t.expect(t.ev({ type: "catalog" }), "timer:off load:b", "a removed")
    t.expect(t.failed("b"), "load:c", "b failed")
    t.expect(t.ready("c"), "show:c", "c shown")

    // A sync inserts a photo before the one read ahead: the next is the viewer's next.
    t = scenario("inserted ahead", ["a", "b", "c"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.view.keys.splice(1, 0, "x")
    t.expect(t.ev({ type: "catalog" }), "load:x", "x is next now")
    // ... or before the first photo, still loading: the viewer follows it by key.
    t = scenario("inserted before start", ["a", "b"])
    t.ev({ type: "start" })
    t.view.keys.splice(0, 0, "z"); t.view.viewerIndex = 1
    t.expect(t.ev({ type: "catalog" }), "load:a", "still a")

    // An arrow while the interval's photo is still loading asks for that photo, not the
    // one after it; arrows before the first photo appears move on.
    t = scenario("arrow when due", ["a", "b", "c"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.ev({ type: "timer" })
    t.expect(t.ev({ type: "arrow", dir: 1 }), "timer:off load:b", "asks for b")
    t.expect(t.ready("b"), "show:b", "b")
    t = scenario("arrow before first", ["a", "b", "c"])
    t.ev({ type: "start" })
    t.expect(t.ev({ type: "arrow", dir: 1 }), "timer:off load:b", "moves on from a")
    t.expect(t.ready("a"), "", "a passed")
    t.expect(t.ready("b"), "show:b", "b")

    // A view of one photo doesn't fade it onto itself every interval; a photo added later
    // is shown at the next one.
    t = scenario("one photo", ["a"])
    t.ev({ type: "start" }); t.ready("a")
    t.expect(t.ev({ type: "faded" }), "timer:on", "nothing to read ahead")
    t.expect(t.ev({ type: "timer" }), "timer:on", "nothing to show: looks again next interval")
    t.view.keys.push("b")
    t.expect(t.ev({ type: "timer" }), "load:b", "a photo was added")
    t.expect(t.ready("b"), "show:b", "shown at once: its interval passed")

    // Right then Left before the photo asked for appears takes the step back.
    t = scenario("step back", ["a", "b", "c", "d"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.expect(t.ev({ type: "arrow", dir: 1 }), "timer:off load:b", "right")
    t.expect(t.ev({ type: "arrow", dir: -1 }), "timer:off timer:on", "left: back to a")
    t.expect(t.ready("b"), "", "b no longer wanted")
    t.expect(t.ev({ type: "timer" }), "load:b", "the interval goes on")

    // Space right after an arrow doesn't drop the photo it asked for.
    t = scenario("arrow then pause", ["a", "b", "c"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.ev({ type: "arrow", dir: 1 })
    t.expect(t.ev({ type: "space" }), "timer:off", "pause while b loads")
    t.expect(t.ready("b"), "show:b", "b appears, paused")

    // A backward search that found nothing else to show looks again backwards.
    t = scenario("left exhausted", ["a", "b", "c"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.view.viewerIndex = 0
    t.expect(t.ev({ type: "arrow", dir: -1 }), "timer:off load:c", "left from a")
    t.expect(t.failed("c"), "load:b", "on to b")
    t.expect(t.failed("b"), "timer:on", "only a can be shown")
    t.expect(t.ev({ type: "timer" }), "load:c", "again from c, going left")
    t.expect(t.ready("c"), "show:c", "c came back")

    // Paused, Right past a run of unreadable photos carries on where the search parked.
    t = scenario("paused search", many)
    t.ev({ type: "start" }); t.ready("p0"); t.ev({ type: "faded" })
    t.ev({ type: "space" })
    t.ev({ type: "arrow", dir: 1 })
    for (let i = 1; i < 50; ++i)
        t.failed("p" + i)
    t.expect(t.failed("p50"), "", "a batch failed: parked")
    t.expect(t.ev({ type: "arrow", dir: 1 }), "timer:off load:p51", "right goes on from p51")

    // A search that parks going backwards past the first photo carries on from the last.
    t = scenario("backwards", many)
    t.view.viewerIndex = 50
    t.ev({ type: "start" }); t.ready("p50"); t.ev({ type: "faded" })
    t.ev({ type: "arrow", dir: -1 })
    for (let i = 49; i > 0; --i)
        t.failed("p" + i)
    t.expect(t.failed("p0"), "timer:on", "a batch failed, down to the first")
    t.expect(t.ev({ type: "timer" }), "load:p119", "on from the last")

    // An interval that ends during a fade (a replacement for a removed photo) doesn't cut
    // the next photo's interval short.
    t = scenario("tick in fade", ["a", "b", "c"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" })
    t.view.keys.splice(0, 1)
    t.ev({ type: "catalog" })
    t.expect(t.ready("b"), "show:b", "replacement")
    t.expect(t.ev({ type: "timer" }), "", "tick during the fade")
    t.expect(t.ev({ type: "faded" }), "timer:on load:c", "its own interval")
    t.expect(t.ready("c"), "", "c waits for it")

    // A sync changes the photo read ahead: the old revision is never shown.
    t = scenario("changed ahead", ["a", "b"])
    t.ev({ type: "start" }); t.ready("a"); t.ev({ type: "faded" }); t.ready("b")
    t.view.rev["b"] = 1
    t.expect(t.ev({ type: "timer" }), "load:b", "due with an old revision")
    t.expect(t.ev({ type: "ready", key: "b", url: "display/b?r=0" }), "", "the old one landing late")
    t.expect(t.ready("b"), "show:b", "the new one")

    // An empty view ends at once.
    t = scenario("empty", [])
    t.expect(t.ev({ type: "start" }), "stop:", "start")
    return problems
}
