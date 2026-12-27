/* LRCLIB lookup and manual scrolling for the AirPlay music view. */
function createMusicLyrics(frame) {
    var lookupDelay = 500;
    var nextRequestAt = 0;
    var request = null, timer = null, track = null, complete = false, visible = false;
    // webOS 2 has no KeyboardEvent.repeat: a held key arrives as new presses.
    var held = 0, heldAt = 0;
    function keyUp(event) {
        if (event.keyCode === held) held = 0;
    }
    document.addEventListener("keyup", keyUp, true);
    var panel = append("div", "lyrics-panel", frame);
    var view = append("div", "lyrics-text", panel);
    var back = append("button", "lyrics-back", panel);
    var open = append("button", "lyrics-open-button", frame);
    panel.style.display = open.style.display = "none";
    back.textContent = "Blue / OK: Back";
    open.textContent = "Blue: Lyrics";

    function append(tag, className, parent) {
        var node = document.createElement(tag);
        node.className = className;
        parent.appendChild(node);
        return node;
    }
    function cancel() {
        clearTimeout(timer);
        timer = null;
        var previous = request;
        request = null;
        if (previous) previous.abort();
    }
    function normalize(value) {
        return typeof value === "string" ? value.trim().toLowerCase().replace(/\s+/g, " ") : "";
    }
    function searchTitle(name) {
        return name.replace(/\s+\((?:из\s+(?:фильма|сериала|мультфильма)|from\s+(?:the\s+)?(?:film|movie|soundtrack))\s+[^)]+\)\s*$/i, "").trim() || name;
    }
    function body(record) {
        var value = record.plainLyrics;
        if (typeof value !== "string" || !value.trim()) {
            value = record.syncedLyrics;
            if (typeof value !== "string" || value.length > 65536) return "";
            value = value.split(/\r?\n/).filter(function (line) {
                return /^\[\d{1,3}:\d\d(?:[.:]\d{1,3})?\]/.test(line);
            }).map(function (line) {
                return line.replace(/^(?:\[\d{1,3}:\d\d(?:[.:]\d{1,3})?\])+/, "").trim();
            }).join("\n");
        }
        return value.length <= 65536 ? value.trim() : "";
    }
    function findMatch(results, title, artist, duration) {
        var best = "", score = Infinity;
        for (var i = 0; i < results.length; i++) {
            var record = results[i];
            if (!record || record.instrumental || typeof record.trackName !== "string" ||
                normalize(searchTitle(record.trackName)) !== normalize(title) ||
                normalize(record.artistName) !== normalize(artist)) continue;
            var lyrics = body(record);
            var distance = duration && typeof record.duration === "number"
                ? Math.abs(record.duration - duration) : Infinity;
            if (lyrics && (!best || distance < score)) {
                best = lyrics;
                score = distance;
            }
        }
        return best;
    }
    function schedule(search) {
        timer = setTimeout(function () {
            timer = null;
            if (visible && track) lookup(search);
        }, Math.max(search ? 0 : lookupDelay, nextRequestAt - Date.now()));
    }
    function lookup(search) {
        var title = search ? searchTitle(track.title) : track.title;
        var url = "https://lrclib.net/api/" + (search ? "search" : "get") +
            "?track_name=" + encodeURIComponent(title) + "&artist_name=" + encodeURIComponent(track.artist);
        if (!search && track.album) url += "&album_name=" + encodeURIComponent(track.album);
        if (!search && track.duration) url += "&duration=" + track.duration;
        var xhr = request = new XMLHttpRequest();
        function finish(message, done) {
            request = null;
            complete = done;
            view.textContent = message;
        }
        function missing() {
            if (search) finish("No lyrics found for this track.", true);
            else {
                request = null;
                schedule(true);
            }
        }
        xhr.onload = function () {
            if (request !== xhr) return;
            if (xhr.status === 404) { missing(); return; }
            if (xhr.status === 429 || xhr.status === 503) {
                var retry = Number(xhr.getResponseHeader("Retry-After"));
                nextRequestAt = Math.max(nextRequestAt, Date.now() + (retry > 0 ? retry : 60) * 1000);
            }
            if (xhr.status !== 200) { finish("Lyrics unavailable. Reopen Lyrics to retry.", false); return; }
            var data;
            try {
                if (xhr.responseText.length > 262144) throw new Error("Lyrics response too large");
                data = JSON.parse(xhr.responseText);
            } catch (err) { finish("Lyrics unavailable.", false); return; }
            if (search ? !Array.isArray(data) : !data || typeof data !== "object" || Array.isArray(data)) {
                finish("Lyrics unavailable.", false);
                return;
            }
            if (!search && data.instrumental) { finish("Instrumental track.", true); return; }
            var lyrics = search ? findMatch(data, title, track.artist, track.duration) : body(data);
            if (lyrics) finish(lyrics, true);
            else missing();
        };
        xhr.onerror = xhr.ontimeout = function () {
            if (request === xhr) finish("Lyrics unavailable. Reopen Lyrics to retry.", false);
        };
        try {
            xhr.open("GET", url, true);
            xhr.setRequestHeader("X-User-Agent", "RPiPlay webOS (https://github.com/lastowl/RPiPlay)");
            xhr.timeout = 8000;
            nextRequestAt = Date.now() + lookupDelay;
            xhr.send();
        } catch (err) { finish("Lyrics unavailable.", false); }
    }
    function syncView() {
        if (!visible) return;
        if (!track) view.textContent = "Waiting for track information.";
        else if (!complete && !request && timer === null) {
            view.textContent = "Finding lyrics…";
            schedule(false);
        }
    }
    function toggle() {
        visible = !visible;
        panel.style.display = visible ? "" : "none";
        if (!visible) cancel();
        syncView();
    }
    open.onclick = back.onclick = function (event) {
        event.stopPropagation();
        toggle();
    };
    panel.onclick = function (event) { event.stopPropagation(); };
    return {
        update: function (title, artist, album, durationMs) {
            if (track && track.title === title && track.artist === artist && track.album === album) {
                if (durationMs && durationMs <= 3600000) track.duration = Math.round(durationMs / 1000);
                return;
            }
            cancel();
            complete = false;
            track = title && artist ? {title:title, artist:artist, album:album,
                duration:durationMs && durationMs <= 3600000 ? Math.round(durationMs / 1000) : 0} : null;
            view.textContent = "";
            view.scrollTop = 0;
            open.style.display = track ? "" : "none";
            syncView();
        },
        keyDown: function (event) {
            var key = event.keyCode;
            if ((key === 406 && (track || visible)) || (key === 13 && visible)) {
                var now = Date.now();
                // A press is new if the key was up, or silent for a second.
                if (!event.repeat && (held !== key || now - heldAt > 1000)) toggle();
                held = key;
                heldAt = now;
                return true;
            }
            if (visible && (key === 38 || key === 40)) {
                view.scrollTop += Math.floor(view.clientHeight * 0.8) * (key === 38 ? -1 : 1);
                return true;
            }
            return false;
        },
        stop: function () {
            cancel();
            document.removeEventListener("keyup", keyUp, true);
        }
    };
}
