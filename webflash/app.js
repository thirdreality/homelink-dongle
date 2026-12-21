/* HomeLink Flasher for Web: guided flow (connect -> detect version -> choose firmware -> flash).
 * The serial transport class below is taken unchanged from the SDK web flasher (see tools/make_webflash_v2.py). */
(function () {
  "use strict";
  const { concatBytes, bytesToHex, formatErrorCode } = window.BflbFlashProtocol;
  const { BflbFlasher, BAUD_RATE } = window.BflbFlasher;
  const { tokenProblem, parseStatus, parseAnswer } = window.HlToken;
  /* CH340 family USB id. Shared by every CH340 adapter, so other CH340 devices are listed too. */
  const PORT_FILTERS = [{ usbVendorId: 0x1a86, usbProductId: 0x7523 }];
  const CHIP = "bl616cl";
  const VERSION_PREFIX = "homelink616-";
  const $ = (id) => document.getElementById(id);
  const delay = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
  const enc = new TextEncoder();

  class SerialTransport {
    constructor(serialPort) {
      this.port = serialPort;
      this.reader = null;
      this.writer = null;
      this.buffer = new Uint8Array();
      this.waiters = new Set();
      this.readError = null;
      this.closed = false;
    }

    async open() {
      await this.port.open({
        baudRate: BAUD_RATE,
        dataBits: 8,
        stopBits: 1,
        parity: "none",
        flowControl: "none",
        bufferSize: 32768,
      });
      this.reader = this.port.readable.getReader();
      this.writer = this.port.writable.getWriter();
      this.baudRate = BAUD_RATE;
      this.closed = false;
      this.readLoop = this.pump();
    }

    async pump() {
      try {
        while (!this.closed) {
          const { value, done } = await this.reader.read();
          if (done) break;
          if (value && value.length) {
            this.buffer = concatBytes(this.buffer, value);
            this.wakeWaiters();
          }
        }
      } catch (error) {
        if (!this.closed) this.readError = error;
      } finally {
        this.wakeWaiters();
      }
    }

    wakeWaiters() {
      for (const resolve of this.waiters) resolve();
      this.waiters.clear();
    }

    async waitForData(timeoutMs) {
      if (this.readError) throw this.readError;
      return new Promise((resolve, reject) => {
        let timer;
        const wake = () => {
          clearTimeout(timer);
          this.waiters.delete(wake);
          resolve();
        };
        timer = setTimeout(() => {
          this.waiters.delete(wake);
          reject(new Error("Timed out waiting for the device"));
        }, timeoutMs);
        this.waiters.add(wake);
      });
    }

    async readExactly(length, timeoutMs = 3000) {
      const deadline = performance.now() + timeoutMs;
      while (this.buffer.length < length) {
        const remaining = deadline - performance.now();
        if (remaining <= 0) throw new Error("Timed out waiting for the device");
        await this.waitForData(remaining);
      }
      const result = this.buffer.slice(0, length);
      this.buffer = this.buffer.slice(length);
      return result;
    }

    async readUntil(sequence, timeoutMs = 3000) {
      const deadline = performance.now() + timeoutMs;
      while (true) {
        const index = findSequence(this.buffer, sequence);
        if (index >= 0) {
          const result = this.buffer.slice(0, index + sequence.length);
          this.buffer = this.buffer.slice(index + sequence.length);
          return result;
        }
        const remaining = deadline - performance.now();
        if (remaining <= 0) throw new Error("Timed out waiting for the handshake reply");
        await this.waitForData(remaining);
      }
    }

    async write(bytes) {
      await this.writer.write(bytes);
    }

    async setSignals(signals) {
      await this.port.setSignals(signals);
    }

    async releaseStreams() {
      let cleanupError = null;
      if (this.reader) {
        const reader = this.reader;
        try {
          await reader.cancel();
          if (this.readLoop) await this.readLoop;
        } catch (_) {
          // Still try to release the lock so writer cleanup is not skipped.
        }
        try {
          reader.releaseLock();
          this.reader = null;
        } catch (error) {
          cleanupError = error;
        }
      }
      if (this.writer) {
        try {
          this.writer.releaseLock();
          this.writer = null;
        } catch (error) {
          cleanupError ||= error;
        }
      }
      if (!this.reader) this.readLoop = null;
      if (cleanupError) throw cleanupError;
    }

    clearInput() {
      this.buffer = new Uint8Array();
    }

    async readAck(timeoutMs = 3000) {
      const ack = await this.readExactly(2, timeoutMs);
      const text = String.fromCharCode(ack[0], ack[1]);
      if (text === "OK" || text === "PD") return { status: text };
      if (text === "FL") {
        const errorBytes = await this.readExactly(2, timeoutMs);
        const code = errorBytes[0] | (errorBytes[1] << 8);
        throw new Error(`Device returned error ${formatErrorCode(code)}`);
      }
      throw new Error(`Invalid device reply 0x${bytesToHex(ack)}`);
    }

    async readResponse(timeoutMs = 3000) {
      const ack = await this.readAck(timeoutMs);
      if (ack.status !== "OK") throw new Error(`Unexpected device reply ${ack.status}`);
      const lengthBytes = await this.readExactly(2, timeoutMs);
      const length = lengthBytes[0] | (lengthBytes[1] << 8);
      return this.readExactly(length, timeoutMs);
    }

    async close() {
      this.closed = true;
      this.wakeWaiters();
      await this.releaseStreams();
      if (this.port.readable?.locked || this.port.writable?.locked) {
        throw new Error("The serial stream is still locked");
      }
      if (this.port.readable || this.port.writable) await this.port.close();
    }
  }

  function findSequence(haystack, needle) {
    outer: for (let index = 0; index <= haystack.length - needle.length; index += 1) {
      for (let inner = 0; inner < needle.length; inner += 1) {
        if (haystack[index + inner] !== needle[inner]) continue outer;
      }
      return index;
    }
    return -1;
  }


  let port = null, transport = null, busy = false;
  let manifest = [], target = null, customImage = null, pendingChoice = null;
  let current = { state: "none", version: "" };   /* state: none | app | old | silent */
  const logLines = [];

  function log(message, level = "info") {
    const line = `${new Date().toISOString().slice(11, 23)} ${message}`;
    logLines.push(`[${level}] ${line}`);
    const row = document.createElement("div"); if (level !== "info") row.className = level; row.textContent = line;
    $("log").appendChild(row); $("log").scrollTop = $("log").scrollHeight;
  }
  function headline(text, kind) { $("headline").textContent = text; $("headline").className = kind || ""; }
  function sub(text) { $("sub").textContent = text || ""; }
  function progress(value) { $("bar").classList.toggle("on", value !== null); if (value !== null) $("bar-fill").style.width = `${Math.max(0, Math.min(100, value))}%`; }
  function short(version) { return version && version.startsWith(VERSION_PREFIX) ? version.slice(VERSION_PREFIX.length) : (version || ""); }
  function formatSize(size) { return size < 1024 * 1024 ? `${(size / 1024).toFixed(1)} KiB` : `${(size / 1024 / 1024).toFixed(2)} MiB`; }
  function channelOf(item) { return item.channel || (/rc|beta|test/i.test(item.version?.[0] || item.file) ? "Pre-release" : "Stable"); }

  function render() {
    const connected = !!transport;
    $("step-1").classList.remove("off"); $("step-2").classList.toggle("off", !connected); $("step-3").classList.toggle("off", !connected);
    const info1 = $("info-1"), info2 = $("info-2"), info3 = $("info-3");
    if (!connected) {
      info1.innerHTML = ""; const b = document.createElement("button"); b.className = "btn"; b.id = "connect"; b.textContent = "Connect"; b.disabled = busy || !("serial" in navigator); b.onclick = connect; info1.appendChild(b);
      info2.innerHTML = ""; info3.innerHTML = ""; return;
    }
    const cur = current.state === "app" ? short(current.version) : current.state === "old" ? "older than 0.9.0 (version not reported)" : current.state === "silent" ? "no answer (download mode or no firmware)" : "…";
    info1.innerHTML = `<small>Current device:</small><div class="v" id="dev-v">HomeLink dongle</div><small>Current firmware:</small><div class="v" id="cur-v"></div>`;
    $("cur-v").textContent = cur; if (current.strap === "1") $("dev-v").textContent = "HomeLink dongle (auto-recovery board)";
    const d = document.createElement("button"); d.className = "link"; d.textContent = "Disconnect"; d.disabled = busy; d.onclick = () => disconnect("Disconnected"); info1.appendChild(d);
    info2.innerHTML = `<small>Upgrade to:</small><div class="v" id="tgt-v"></div><span class="tag" id="tgt-tag"></span><br>`;
    if (customImage) { $("tgt-v").textContent = `Custom: ${customImage.name}`; $("tgt-tag").textContent = formatSize(customImage.data.length); }
    else if (target) { $("tgt-v").textContent = short(target.version?.[0] || target.file); $("tgt-tag").textContent = channelOf(target); }
    else { $("tgt-v").textContent = "no firmware available"; $("tgt-tag").style.display = "none"; }
    const c = document.createElement("button"); c.className = "link"; c.textContent = "Change firmware >"; c.disabled = busy; c.onclick = openDialog; info2.appendChild(c);
    info3.innerHTML = ""; const f = document.createElement("button"); f.className = "btn"; f.textContent = "Flash"; f.disabled = busy || (!target && !customImage) || current.state === "none"; f.onclick = flash; info3.appendChild(f);
    renderToken();
  }

  /* The token box is static HTML: only its text, visibility and enabled state change, so what was typed is kept. */
  function renderToken() {
    const box = $("tokenbox"), t = current.token, show = !!transport && current.state === "app";
    box.classList.toggle("on", show); if (!show) return;
    let text = "The token state could not be read from the dongle.", form = false, canClear = false;
    if (t && t.supported === false) text = "This firmware has its token built in and cannot store yours. Flash the firmware offered above first.";
    else if (t && t.source === "none") { text = "There is no Muse SDK token on this dongle. The Muse app cannot finish setting it up until you store yours."; form = true; }
    else if (t && t.source === "device") { text = "A token is stored on this dongle. You can replace it or remove it."; form = true; canClear = true; }
    else if (t && t.source === "build") { text = "This firmware was built with a token. A token you store here is used instead of it."; form = true; }
    if (t && t.pairedWithAnother) text += " The dongle was set up with a different token: hold the side key for 5 seconds, then add it in the Muse app again.";
    $("token-state").textContent = text;
    $("token-form").style.display = form ? "" : "none";
    $("token-in").disabled = busy; $("token-save").disabled = busy; $("token-clear").disabled = busy;
    $("token-clear").style.display = canClear ? "" : "none";
  }

  function verdict() {
    if (customImage) return "Ready to flash the custom firmware";
    if (!target) return "The firmware list could not be loaded; you can flash a custom file";
    const t = target.version?.[0] || "";
    if (current.state === "app" && current.version === t) return "The firmware is already this version; you can flash it again or change firmware";
    if (current.state === "app") return `Ready to change ${short(current.version)} to ${short(t)}`;
    if (current.state === "old") return `The dongle runs an older firmware; ready to flash ${short(t)}`;
    return `The dongle did not answer; it may be in download mode. Ready to flash ${short(t)}`;
  }

  async function loadManifest() {
    try {
      const r = await fetch(`firmware/manifest.json?t=${Date.now()}`, { cache: "no-store" }); if (!r.ok) throw new Error(`HTTP ${r.status}`);
      manifest = await r.json(); target = manifest[0] || null; log(`Firmware list: ${manifest.map((m) => short(m.version?.[0] || m.file)).join(", ")}`);
    } catch (error) { log(`Firmware list not available: ${error.message}`, "warn"); }
    render();
  }

  async function readText(ms) { await delay(ms); const text = new TextDecoder("utf-8", { fatal: false }).decode(transport.buffer); transport.clearInput(); return text; }

  /* Boards with the reset line wired to RTS are held in reset while RTS is asserted, and browsers may assert it on open.
   * Release both lines; the firmware then needs a few seconds to boot, so the version query is retried. */
  async function releaseLines() {
    try { await transport.setSignals({ dataTerminalReady: false, requestToSend: false }); log("Control lines released (DTR and RTS off)"); }
    catch (error) { log(`Could not set the control lines: ${error.message}`, "warn"); }
  }
  async function pulseReset() {
    await transport.setSignals({ requestToSend: true }); await delay(60); await transport.setSignals({ requestToSend: false });
  }
  async function queryVersion(attempts) {
    let text = "";
    for (let n = 1; n <= attempts; n += 1) {
      transport.clearInput(); await transport.write(enc.encode("\r\n")); await delay(150); transport.clearInput();
      await transport.write(enc.encode("hl_cloud status\r\n"));
      const part = await readText(1500); text += part;
      if (/\[fw\] version=|\[p5\] cloud:|\[p7\] tunnel:/.test(part)) { log(`Version query answered on attempt ${n}`); return part; }
      log(`Version query attempt ${n}: ${part.length} bytes, no answer yet`);
    }
    return text;
  }

  /* Typed slowly: a burst at this baud rate can lose characters in the dongle's shell. */
  async function sendSlow(text) { for (const ch of text + "\r\n") { await transport.write(enc.encode(ch)); await delay(8); } }
  async function tokenStatus() {
    for (let n = 1; n <= 3; n += 1) {
      transport.clearInput(); await transport.write(enc.encode("\r\n")); await delay(150); transport.clearInput();
      await sendSlow("hl_token status");
      const status = parseStatus(await readText(1200));
      if (status) { log(status.supported ? `Token on the dongle: ${status.source}${status.pairedWithAnother ? ", set up with a different one" : ""}` : "This firmware cannot store a token"); return status; }
    }
    log("No answer to the token state query", "warn"); return null;
  }
  /* The dongle restarts after a change. Nothing the dongle echoes is logged or shown: it contains the token. */
  async function tokenChange(command, wanted, doing) {
    busy = true; $("token-msg").textContent = ""; $("done-mark").classList.remove("on"); headline(doing); render();
    let answer = null;
    try {
      for (let n = 1; n <= 3; n += 1) {
        transport.clearInput(); await transport.write(enc.encode("\r\n")); await delay(150); transport.clearInput();
        await sendSlow(command);
        answer = parseAnswer(await readText(2500)); log(`Token change, attempt ${n}: ${answer || "no answer"}`);
        if (answer === wanted || answer === "error_storage" || answer === "none_stored") break;
      }
      if (answer !== wanted) return answer;
      sub("The dongle is restarting"); await delay(3500);
      const m = /\[fw\] version=(\S+)/.exec(await queryVersion(4)); if (m) current.version = m[1];
      current.token = await tokenStatus(); sub("");
      return answer;
    } catch (error) { log(`Token change: ${error.message}`, "error"); return null; }
    finally { busy = false; render(); }
  }
  async function saveToken() {
    if (busy || !transport) return;
    const token = $("token-in").value.trim(), problem = tokenProblem(token);
    if (problem) { $("token-msg").textContent = problem; return; }
    const answer = await tokenChange(`hl_token set ${token}`, "ok", "Storing your token on the dongle…");
    if (answer === "ok" && current.token && current.token.source === "device") { $("token-in").value = ""; headline("Your token is stored on the dongle. You can now add it in the Muse app", "ok"); $("done-mark").classList.add("on"); }
    else if (answer === "ok") headline("The dongle accepted the token but did not report it after restarting. Unplug it, plug it in and click Connect", "err");
    else if (answer === "error_storage") headline("The dongle could not save the token", "err");
    else if (answer === "error_invalid") headline("The dongle did not accept the token. Copy it again from gadgets.muse.ai", "err");
    else headline("The dongle did not answer. Unplug it, plug it in, click Connect and try again", "err");
  }
  async function clearToken() {
    if (busy || !transport) return;
    if (!window.confirm("Remove the token stored on this dongle?")) return;
    const answer = await tokenChange("hl_token clear", "cleared", "Removing the token from the dongle…");
    if (answer === "cleared") headline("The token was removed from the dongle");
    else if (answer === "none_stored") { current.token = await tokenStatus(); render(); headline("There was no token stored on the dongle"); }
    else headline("The token was not removed. Unplug the dongle, plug it in, click Connect and try again", "err");
  }

  async function detect() {
    headline("Detecting firmware version…"); sub("A few seconds"); current = { state: "none", version: "" }; render();
    const text = await queryVersion(4);
    const m = /\[fw\] version=(\S+)(?: built=([^\r\n]*))?/.exec(text);
    if (m) { const strap = /hw_strap=(\d)/.exec(text); current = { state: "app", version: m[1], strap: strap ? strap[1] : null }; log(`Dongle reports ${m[1]}${m[2] ? ` (built ${m[2]})` : ""}${strap ? `, hardware strap ${strap[1]}` : ""}`, "success"); }
    else if (/\[p5\] cloud:|\[p7\] tunnel:|hl_cloud/.test(text)) { current = { state: "old", version: "" }; log("Firmware answered without a version line (older than 0.9.0)", "warn"); }
    else { current = { state: "silent", version: "" }; log(`No answer to the version query (${text.length} bytes received)`, "warn"); }
    if (current.state === "app") current.token = await tokenStatus();
    headline(verdict()); sub(""); render();
  }

  async function connect() {
    if (busy) return; busy = true; $("manual").classList.remove("on"); $("done-mark").classList.remove("on"); progress(null); render();
    try {
      port = await navigator.serial.requestPort({ filters: PORT_FILTERS });
      const info = port.getInfo(); log(`Port chosen: USB ${(info.usbVendorId || 0).toString(16)}:${(info.usbProductId || 0).toString(16)}`);
      transport = new SerialTransport(port); await transport.open(); log(`Serial port open at ${BAUD_RATE} baud`);
      await releaseLines();
      await detect();
    } catch (error) {
      if (error.name === "NotFoundError") { headline("No device was chosen. Click Connect and pick the dongle", "err"); log("Port dialog closed without a choice", "warn"); }
      else { headline(`Could not connect: ${error.message}`, "err"); log(`Connect failed: ${error.message}`, "error"); }
      await disconnect(null);
    } finally { busy = false; render(); }
  }

  async function disconnect(message) {
    const t = transport; transport = null; port = null; current = { state: "none", version: "" }; $("done-mark").classList.remove("on");
    if (t) { try { await t.close(); } catch (error) { log(`Closing the port: ${error.message}`, "warn"); } }
    if (message) { headline(message); sub(""); progress(null); }
    render();
  }

  async function imageToFlash() {
    if (customImage) return customImage.data;
    sub("Downloading the firmware image"); const r = await fetch(`firmware/${target.file}`, { cache: "no-store" }); if (!r.ok) throw new Error(`Firmware download failed: HTTP ${r.status}`);
    const buf = await r.arrayBuffer(); const digest = bytesToHex(new Uint8Array(await crypto.subtle.digest("SHA-256", buf)));
    if (target.sha256 && digest !== target.sha256) throw new Error("The downloaded image does not match its SHA-256 in the firmware list");
    log(`Image ${target.file}: ${buf.byteLength} bytes, SHA-256 ${digest.slice(0, 16)}… matches the list`);
    return new Uint8Array(buf);
  }

  /* Reset with RTS, then ask for BOOT with DTR. A board with the auto-download circuit enters the BootROM.
   * A board with only the reset line restarts; it enters the BootROM if the BOOT button is being held. */
  async function enterByLines() {
    await transport.setSignals({ dataTerminalReady: false, requestToSend: true }); await delay(60);
    await transport.setSignals({ dataTerminalReady: true, requestToSend: false }); await delay(200);
    await transport.setSignals({ dataTerminalReady: false, requestToSend: false }); await delay(30);
    transport.clearInput();
  }

  async function flash() {
    if (busy || !transport) return; busy = true; $("manual").classList.remove("on"); $("done-mark").classList.remove("on"); render();
    headline("Flashing, do not remove the device or close the browser"); progress(1);
    let stage = "prepare";
    try {
      const image = await imageToFlash();
      const ways = [(current.state === "app" || current.state === "old") ? "command" : "direct", "lines"];
      let result = null, lastError = null, entered = "";
      for (const how of ways) {
        stage = "enter";
        if (how === "command") { sub("Asking the dongle to enter download mode"); log("Sending the restart-into-download-mode command"); await transport.write(enc.encode("\r\nreboot uart\r\n")); await delay(700); transport.clearInput(); }
        else if (how === "lines") { sub("Trying the reset and BOOT control lines"); log("Entering download mode with the control lines (RTS reset, DTR boot)"); await enterByLines(); }
        else log("No answer from the firmware: trying the BootROM directly");
        stage = "handshake";
        const started = Date.now(); let eraseLogged = false;
        const flasher = new BflbFlasher(transport, {
          onLog: (message, level) => { if (message === "Erasing flash") { if (!eraseLogged) { eraseLogged = true; log("Erasing flash"); } return; } log(message, level); },
          onProgress: (value, name, detail) => {
            progress(value);
            if (name === "write" && detail?.total) { const done = detail.written / detail.total; const el = (Date.now() - started) / 1000; const left = done > 0.03 ? Math.max(0, Math.round(el / done - el)) : null; sub(`Writing ${formatSize(detail.written)} / ${formatSize(detail.total)}${left !== null ? `, about ${left} s left` : ""}`); }
            else sub({ handshake: "Entering download mode", "boot-info": "Reading chip info", "flash-config": "Configuring flash", erase: "Erasing", verify: "Verifying", hash: "Verifying", done: "Done" }[name] || name);
            if (name !== "handshake") stage = "flashing";
          },
          isCancelled: () => false,
        });
        try { result = await flasher.flashWhole(image, { chip: CHIP, autoReset: false, runAfterFlash: false }); entered = how; break; }
        catch (error) { if (stage !== "handshake") throw error; lastError = error; log(`Download mode not reached (${how}): ${error.message}`, "warn"); }
      }
      if (!result) throw lastError;
      log(`Download mode was entered by: ${entered}`);
      log(`Flashed and verified in ${(result.elapsedMs / 1000).toFixed(1)} s, flash SHA-256 ${bytesToHex(result.sha256).slice(0, 16)}…`, "success");
      stage = "restart"; sub("Restarting the dongle"); await restartAndCheck();
    } catch (error) {
      log(`${stage}: ${error.message}`, "error"); progress(null); sub("");
      if (stage === "handshake" || stage === "enter") { headline("The dongle did not enter download mode", "err"); $("manual").classList.add("on"); }
      else headline(`Flashing failed: ${error.message}`, "err");
    } finally { busy = false; render(); }
  }

  /* After a verified write: ask the loader to reset the chip (best effort), then look for the new version line.
   * If the dongle stays silent the user is told to replug it; the write itself has already been verified. */
  async function restartAndCheck() {
    const { buildFrame } = window.BflbFlashProtocol;
    try { await transport.write(buildFrame(0x21, new Uint8Array(), true)); } catch (error) { log(`Reset command not sent: ${error.message}`, "warn"); }
    await delay(300);
    try { await pulseReset(); log("Reset pulse sent on RTS"); } catch (error) { log(`RTS reset pulse not sent: ${error.message}`, "warn"); }
    await delay(1500);
    let version = "";
    try { const m = /\[fw\] version=(\S+)/.exec(await queryVersion(4)); if (m) version = m[1]; } catch (error) { log(`Version check after flashing: ${error.message}`, "warn"); }
    progress(null); sub(""); $("done-mark").classList.add("on");
    if (version) {
      current = { state: "app", version }; log(`Dongle restarted and reports ${version}`, "success");
      try { current.token = await tokenStatus(); } catch (error) { log(`Token state after flashing: ${error.message}`, "warn"); }
      const needs = current.token && current.token.supported && current.token.source === "none";
      headline(`Firmware flashing complete. The dongle now runs ${short(version)}${needs ? ". Next: store your Muse SDK token below" : ""}`, "ok");
    }
    else { current = { state: "silent", version: "" }; headline("Firmware flashing complete. Unplug the dongle and plug it back in to start it", "ok"); log("No version line after the reset command; a replug is needed", "warn"); }
  }

  function openDialog() {
    pendingChoice = customImage ? "custom" : (target ? target.file : null);
    const list = $("fw-list"); list.innerHTML = "";
    manifest.forEach((item, index) => {
      const row = document.createElement("div"); row.className = "fwrow"; row.dataset.file = item.file;
      const left = document.createElement("div"); left.textContent = short(item.version?.[0] || item.file) + (index === 0 ? "  (recommended)" : "");
      const note = document.createElement("small"); note.textContent = item.notes || item.label || ""; left.appendChild(note);
      const tag = document.createElement("span"); tag.className = "tag"; tag.textContent = channelOf(item);
      row.append(left, tag); row.onclick = () => { pendingChoice = item.file; mark(); }; list.appendChild(row);
    });
    mark(); $("fw-dialog").showModal();
  }
  function mark() { document.querySelectorAll(".fwrow").forEach((row) => row.classList.toggle("sel", (row.id === "fw-custom" && pendingChoice === "custom") || row.dataset.file === pendingChoice)); }
  async function applyDialog() {
    if (pendingChoice === "custom") {
      const file = $("fw-file").files[0]; if (!file) { $("fw-custom-name").textContent = "Choose a file first"; return; }
      const data = new Uint8Array(await file.arrayBuffer());
      if (data.length < 256 || String.fromCharCode(...data.slice(0, 4)) !== "BFNP") { $("fw-custom-name").textContent = "Not a valid whole.bin (no BFNP header)"; return; }
      customImage = { name: file.name, data }; log(`Custom firmware chosen: ${file.name}, ${data.length} bytes`);
    } else { customImage = null; target = manifest.find((m) => m.file === pendingChoice) || target; }
    $("fw-dialog").close(); if (transport && current.state !== "none") headline(verdict()); render();
  }

  $("fw-custom").onclick = () => { pendingChoice = "custom"; mark(); };
  $("fw-file").onchange = () => { pendingChoice = "custom"; mark(); $("fw-custom-name").textContent = $("fw-file").files[0]?.name || ""; };
  $("fw-apply").onclick = applyDialog; $("fw-close").onclick = () => $("fw-dialog").close();
  $("tool-fw").onclick = openDialog;
  $("token-save").onclick = saveToken; $("token-clear").onclick = clearToken;
  $("token-in").oninput = () => { $("token-msg").textContent = ""; };
  $("tool-log").onclick = () => $("logpanel").classList.toggle("on");
  $("log-clear").onclick = () => { logLines.length = 0; $("log").innerHTML = ""; };
  $("log-download").onclick = () => {
    const blob = new Blob([`HomeLink Flasher log\npage build ${$("build").textContent}\n${navigator.userAgent}\n\n${logLines.join("\n")}\n`], { type: "text/plain" });
    const a = document.createElement("a"); a.href = URL.createObjectURL(blob); a.download = `homelink-flasher-log-${new Date().toISOString().replace(/[:.]/g, "-")}.txt`; a.click(); URL.revokeObjectURL(a.href);
  };
  $("build").textContent = "20261221-1829";
  if (!("serial" in navigator)) { headline("This browser does not support Web Serial. Use desktop Chrome or Edge", "err"); log("navigator.serial is missing", "error"); }
  else navigator.serial.addEventListener("disconnect", (event) => { if (port && event.target === port) { log("The dongle was unplugged", "warn"); const wasBusy = busy; disconnect(wasBusy ? null : "The dongle was unplugged. Plug it in and click Connect"); } });
  render(); loadManifest();
})();
