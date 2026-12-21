// node token.test.js   (exit 0 = all passed)
const { tokenProblem, parseStatus, parseAnswer, redact } = require("./token.js");
const GOOD = "mgst_" + "pageTestOnlyNotARealToken0123456789abcdefg".slice(0, 42) + "A";
let fails = 0;
function eq(name, got, want) { const ok = JSON.stringify(got) === JSON.stringify(want); if (!ok) fails += 1; console.log(`${ok ? "PASS" : "FAIL"} ${name}${ok ? "" : `  got ${JSON.stringify(got)}`}`); }
eq("good token accepted", tokenProblem(GOOD), "");
eq("empty", tokenProblem("") !== "", true);
eq("space inside", tokenProblem(GOOD.slice(0, 20) + " " + GOOD.slice(21)) !== "", true);
eq("wrong prefix", tokenProblem("abcd_" + GOOD.slice(5)) !== "", true);
eq("47 characters", tokenProblem(GOOD.slice(0, 47)) !== "", true);
eq("49 characters", tokenProblem(GOOD + "A") !== "", true);
eq("bad character", tokenProblem(GOOD.slice(0, 20) + "!" + GOOD.slice(21)) !== "", true);
eq("last character a token cannot end in", tokenProblem(GOOD.slice(0, 47) + "B") !== "", true);
eq("status none", parseStatus("hl_token status\r\n@sdk_token status source=none token=none paired_with_another=0\r\nbouffalolab />"), { supported: true, source: "none", pairedWithAnother: false });
eq("status device", parseStatus("@sdk_token status source=device token=set, 48 chars, sha256 12ab paired_with_another=0"), { supported: true, source: "device", pairedWithAnother: false });
eq("status build + paired with another", parseStatus("@sdk_token status source=build token=x paired_with_another=1"), { supported: true, source: "build", pairedWithAnother: true });
eq("old firmware", parseStatus("hl_token status\r\nhl_token: command not found\r\n"), { supported: false });
eq("garbled status", parseStatus("@sdk_tok status sourc"), null);
eq("answer ok", parseAnswer("hl_token set ...\r\n@sdk_token ok\r\n[token] token stored: restarting"), "ok");
eq("answer invalid", parseAnswer("@sdk_token error invalid"), "error_invalid");
eq("answer storage", parseAnswer("@sdk_token error storage"), "error_storage");
eq("answer cleared", parseAnswer("@sdk_token cleared"), "cleared");
eq("answer none stored", parseAnswer("@sdk_token none_stored"), "none_stored");
eq("no answer", parseAnswer("bouffalolab />"), null);
eq("redact", redact(`echo hl_token set ${GOOD} done`), "echo hl_token set mgst_<hidden> done");
console.log(`token.js: ${20 - fails}/20 passed`);
process.exit(fails ? 1 : 0);
