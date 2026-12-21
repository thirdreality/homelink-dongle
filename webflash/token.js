/* HomeLink Flasher: the owner's Muse SDK token. Pure helpers (no DOM, no serial), tested with node (token.test.js).
 * The firmware side is the shell command hl_token (status | set mgst_... | clear). */
(function (root) {
  "use strict";
  /* Same rule as the firmware (identity_sdk_token_valid): mgst_, 48 characters, letters digits _ -, and a last
   * character that a complete token can end in. A wrong token is refused here before anything is sent. */
  function tokenProblem(token) {
    if (!token) return "Enter your token";
    if (/\s/.test(token)) return "The token has a space or a line break in it";
    if (!token.startsWith("mgst_")) return "A Muse SDK token starts with mgst_";
    if (token.length !== 48) return `A token has 48 characters; this one has ${token.length}`;
    if (!/^[A-Za-z0-9_-]+$/.test(token)) return "The token has a character that is not allowed";
    if (!"AEIMQUYcgkosw048".includes(token[47])) return "This is not a complete token; copy it again";
    return "";
  }
  /* Answer to "hl_token status". null = no answer seen; supported:false = firmware without the command. */
  function parseStatus(text) {
    const m = /@sdk_token status source=(device|build|none) token=.*? paired_with_another=([01])/.exec(text);
    if (m) return { supported: true, source: m[1], pairedWithAnother: m[2] === "1" };
    if (/hl_token.*(not found|unknown)|command not found/i.test(text)) return { supported: false };
    return null;
  }
  /* Answer to "hl_token set ..." or "hl_token clear": ok | cleared | none_stored | error_invalid | error_storage | null */
  function parseAnswer(text) {
    const m = /@sdk_token (ok|cleared|none_stored|error (invalid|storage))/.exec(text);
    if (!m) return null;
    return m[2] ? `error_${m[2]}` : m[1];
  }
  /* Anything that is shown or logged goes through this first. */
  function redact(text) { return String(text).replace(/mgst_[A-Za-z0-9_-]+/g, "mgst_<hidden>"); }
  const api = { tokenProblem, parseStatus, parseAnswer, redact };
  if (typeof module !== "undefined" && module.exports) module.exports = api; else root.HlToken = api;
})(typeof self !== "undefined" ? self : this);
