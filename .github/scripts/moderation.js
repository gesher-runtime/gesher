'use strict';

// Removes comments and issue bodies that ask readers to paste a command which
// downloads a script and runs it (for example `iex (irm host)`), posted by
// accounts without repository access. Pure string parsing: nothing from the
// text is ever evaluated, fetched or echoed to the log. See moderation.md.

const crypto = require('crypto');

// author_association values of accounts without write access. Owners, members
// and collaborators are never moderated.
const UNTRUSTED_ASSOCIATIONS = Object.freeze(['NONE', 'FIRST_TIMER', 'FIRST_TIME_CONTRIBUTOR', 'CONTRIBUTOR']);

// The workflow's `if:` runs the job only when the text contains one of these
// (case-insensitively), and classify() applies the same gate, so the tests
// describe exactly what the workflow does. '`' and '&#' cover PowerShell
// escapes and HTML entities; text with none of them is never detected.
const PREFILTER_TOKENS = Object.freeze([
  'iex', 'invoke-', 'irm', 'iwr', 'curl', 'wget', 'download', 'webclient', 'httpclient',
  'bitstransfer', 'scriptblock', 'mshta', 'powershell', 'pwsh', 'enc', '`', '&#',
]);

// GitHub stores at most 65536 characters in a comment or issue body.
const MAX_BODY = 65536;
// A download and the execution it feeds must start this close to each other.
const NEAR = 300;

const REMOVED_ISSUE_TITLE = 'Removed content / תוכן שהוסר';
const REMOVED_ISSUE_BODY = [
  '<!-- gesher-moderation -->',
  '**Removed automatically.** This issue asked readers to run a command that downloads a script ' +
    'from the internet and runs it. Do not run commands like that.',
  '',
  '**הוסר אוטומטית.** הפנייה ביקשה מהקוראים להריץ פקודה שמורידה סקריפט מהאינטרנט ומריצה אותו. ' +
    'אין להריץ פקודות כאלה.',
].join('\n');

// ---------------------------------------------------------------------------
// Text normalisation

const DASHES = /[\u2010-\u2015\u2212\uFE58\uFE63\uFF0D]/g;
const SINGLE_QUOTES = /[\u2018\u2019\u201A\u201B\u2032]/g;
const DOUBLE_QUOTES = /[\u201C\u201D\u201E\u201F\u2033]/g;
const FORMAT_CHARS = /\p{Cf}/gu;

function decodeEntities(text) {
  return text
    .replace(/&#(\d{1,7});?/g, (whole, code) => codePoint(Number(code), whole))
    .replace(/&#x([0-9a-f]{1,6});?/gi, (whole, code) => codePoint(parseInt(code, 16), whole))
    .replace(/&(quot|apos|lt|gt|amp);/gi, (whole, name) =>
      ({quot: '"', apos: "'", lt: '<', gt: '>', amp: '&'})[name.toLowerCase()]);
}

function codePoint(value, fallback) {
  return Number.isInteger(value) && value > 0 && value <= 0x10ffff &&
    !(value >= 0xd800 && value <= 0xdfff) ? String.fromCodePoint(value) : fallback;
}

// The text as a reader sees and copies it: compatibility forms folded,
// entities decoded, invisible format characters (zero-width, bidi marks)
// dropped, and typographic dashes and quotes made ASCII as PowerShell does.
function normalize(text) {
  return decodeEntities(text.normalize('NFKC'))
    .replace(FORMAT_CHARS, '')
    .replace(DASHES, '-')
    .replace(SINGLE_QUOTES, "'")
    .replace(DOUBLE_QUOTES, '"')
    .replace(/\r\n?/g, '\n');
}

const LITERAL = String.raw`(['"])([^'"\n]{0,300})\1`;

// Undoes the string tricks used to hide a command name or a host from a
// keyword search: backtick escapes, [char] codes, 'a'+'b', "{0}{1}" -f and
// -join. Only literal strings are combined; nothing is evaluated.
function deobfuscate(text) {
  let out = text.replace(/`/g, '');
  // Each round at least halves a chain of joined literals; stop when nothing changes.
  for (let round = 0; round < 24; round++) {
    const before = out;
    out = out
      .replace(/\[char\]\s*\(?\s*(0x[0-9a-f]{1,4}|\d{1,5})\s*\)?/gi, (whole, code) => {
        const char = codePoint(Number(code), '');
        return char && !/['"\n]/.test(char) ? `'${char}'` : whole;
      })
      .replace(new RegExp(String.raw`${LITERAL}\s*\+\s*(['"])([^'"\n]{0,300})\3`, 'g'),
        (whole, q1, left, q2, right) => `'${left}${right}'`)
      .replace(new RegExp(String.raw`${LITERAL}\s*-f\s*((?:(['"])[^'"\n]{0,200}\4\s*,\s*){0,15}(['"])[^'"\n]{0,200}\5)`, 'gi'),
        (whole, quote, template, args) => {
          const values = [...args.matchAll(/(['"])([^'"\n]*)\1/g)].map((arg) => arg[2]);
          return `'${template.replace(/\{(\d{1,2})\}/g, (slot, index) => values[index] ?? slot)}'`;
        })
      .replace(/\(\s*((?:(['"])[^'"\n]{0,100}\2\s*,\s*){1,60}(['"])[^'"\n]{0,100}\3)\s*\)\s*-join\s*(['"])\4/gi,
        (whole, list) => `'${[...list.matchAll(/(['"])([^'"\n]*)\1/g)].map((item) => item[2]).join('')}'`);
    if (out === before) break;
  }
  return out;
}

// ---------------------------------------------------------------------------
// Commands

// Something that runs text as PowerShell code.
const EXECUTE = new RegExp([
  String.raw`(?<![\w$.\/:-])(?:iex|invoke-expression)(?![\w-]|\.[a-z])`,
  String.raw`scriptblock\]\s*::\s*create`,
  // & (gcm i*x), & ('iex'), . ($a+$b), & $command
  String.raw`(?<![\w$.\/:-])(?:gcm|get-command)\s+['"]?[\w-]*[*?]`,
  String.raw`(?:^|[\s;|({=])[&.]\s*\(\s*(?:gcm\b|get-command\b|['"$(])`,
  String.raw`(?:^|[\s;|({])&\s*\$\w`,
].join('|'), 'gim');

// Something that downloads from the network.
const DOWNLOAD = new RegExp([
  String.raw`(?<![\w$.\/:-])(?:irm|iwr|curl|wget|invoke-restmethod|invoke-webrequest|start-bitstransfer)(?:\.exe)?(?![\w-]|\.[a-z])`,
  String.raw`\.download(?:string|data|file)(?:async|taskasync)?\s*\(`,
  String.raw`\b(?:net\.)?webclient\b`,
  String.raw`\bhttpclient\b`,
  String.raw`\.getstringasync\s*\(`,
  String.raw`(?<![\w-])bitsadmin(?:\.exe)?\s[^\n]{0,80}[/-]transfer`,
  String.raw`(?<![\w-])certutil(?:\.exe)?\s[^\n]{0,80}-urlcache`,
].join('|'), 'gim');

// mshta runs an HTML application straight from a URL.
const REMOTE_HTA = /(?<![\w-])mshta(?:\.exe)?['"]?\s+['"]?(?:https?:|\\\\|vbscript:|javascript:)/i;

// powershell -EncodedCommand <base64>; PowerShell accepts any prefix of the
// parameter name, '-' or '/', and requires UTF-16LE text.
const ENCODED = /(?<![\w-])[-/](?:e|ec|en|enc|enco|encod|encode|encoded|encodedc|encodedco|encodedcom|encodedcomm|encodedcomma|encodedcomman|encodedcommand)['"]?\s+['"]?([A-Za-z0-9+/]{40,20000}={0,2})(?![A-Za-z0-9+/=])/gi;

// Start offsets of every match, in order. The text is at most MAX_BODY long.
function positions(pattern, text) {
  pattern.lastIndex = 0;
  const found = [];
  for (let match; (match = pattern.exec(text));) {
    found.push(match.index);
    if (match[0].length === 0) pattern.lastIndex++;
  }
  return found;
}

function downloadExecute(text) {
  const runs = positions(EXECUTE, text);
  if (!runs.length) return false;
  const downloads = positions(DOWNLOAD, text);
  // Both lists are sorted: one linear pass finds the closest pair.
  for (let i = 0, j = 0; i < runs.length && j < downloads.length;) {
    if (Math.abs(runs[i] - downloads[j]) <= NEAR) return true;
    if (runs[i] < downloads[j]) i++;
    else j++;
  }
  return false;
}

// The decoded payload of an encoded command, if it is UTF-16LE text.
function decodeUtf16(base64) {
  const bytes = Buffer.from(base64, 'base64');
  if (bytes.length < 20) return null;
  const units = Math.floor(bytes.length / 2);
  let printable = 0;
  for (let i = 0; i < units; i++) {
    const unit = bytes.readUInt16LE(i * 2);
    if (unit === 9 || unit === 10 || unit === 13 || (unit >= 0x20 && unit < 0x7f) ||
        (unit >= 0xa0 && (unit < 0xd800 || unit > 0xdfff))) printable++;
  }
  return printable / units >= 0.9 ? bytes.subarray(0, units * 2).toString('utf16le') : null;
}

// Returns the rule a text breaks, or null. `depth` bounds nested decoding.
function findCommand(text, depth = 0) {
  const plain = deobfuscate(normalize(text));
  if (downloadExecute(plain)) return 'download-execute';
  if (REMOTE_HTA.test(plain)) return 'remote-hta';
  if (depth > 1) return null;
  for (const match of plain.matchAll(ENCODED)) {
    const decoded = decodeUtf16(match[1]);
    if (decoded === null) continue;
    // Gesher's own diagnostics start PowerShell with an encoded local path, so
    // an encoded command counts only if it reaches the network.
    const inner = deobfuscate(normalize(decoded));
    if (findCommand(decoded, depth + 1) || positions(DOWNLOAD, inner).length ||
        /\b(?:https?|ftp):\/\/|\\\\[\w.-]+[@\\]/i.test(inner)) {
      return 'encoded-command';
    }
  }
  return null;
}

// ---------------------------------------------------------------------------
// The author's own words: report, warning or instruction?

// Lines the author wrote, without fenced code and blockquotes (quoted from
// someone else), and without HTML comments, which readers never see.
function authorProse(text) {
  const kept = [];
  let fence = null;
  for (const line of normalize(text).split('\n')) {
    const marker = /^ {0,3}(`{3,}|~{3,})/.exec(line);
    if (fence) {
      if (marker && marker[1][0] === fence[0] && marker[1].length >= fence.length &&
          /^ {0,3}[`~]+\s*$/.test(line)) fence = null;
      continue;
    }
    if (marker) {
      fence = marker[1];
      continue;
    }
    if (/^ {0,3}>/.test(line)) continue;
    // Inline code is shown as a quotation of the command, not as the author's words.
    kept.push(line.replace(/(`+)[^`\n]*?\1/g, ' '));
  }
  // Markup outside code: complete comments and HTML blockquotes, and a comment
  // block that starts a line and is never closed (GitHub hides the rest).
  return kept.join('\n')
    .replace(/<!--[\s\S]*?-->/g, ' ')
    .replace(/(?:^|\n) {0,3}<!--[\s\S]*$/, '\n')
    .replace(/<blockquote\b[\s\S]*?<\/blockquote>/gi, ' ')
    .toLowerCase()
    .split('\n');
}

const SENTENCE = String.raw`(?:^|[.!?:;)]\s+)\s*(?:(?:[-*+]|\d{1,2}[.)]|step\s*\d{1,2}\s*[:.)-]?)\s*)?`;
const EN_LEAD = String.raw`(?:(?:please|pls|just|simply|then|now|first|next|finally|kindly|also|and|so|ok(?:ay)?|to\s+(?:fix|solve|resolve|repair)\s+(?:this|it|that|the\s+\w+)|you\s+(?:can|need\s+to|must|should|have\s+to)|try\s+to|try\s+and)[,:]?\s+){0,3}`;
const HE_LEAD = String.raw`(?:(?:אנא|נא|פשוט|ואז|עכשיו|קודם|בבקשה|כדי\s+ל(?:תקן|פתור)[^,.\n]{0,30},?)\s+){0,2}`;

// An instruction, at the start of a sentence, to open a shell or to run or
// paste something. "Do not run it" and "it tells you to open PowerShell" are
// not instructions; double-quoted text is someone else's words.
const SOLICIT = [
  new RegExp(SENTENCE + EN_LEAD + String.raw`(?:open|launch|start|run)\s+(?:(?:an?|the|your|new|elevated|admin(?:istrator)?|windows)\s+){0,3}(?:powershell|pwsh|terminal|command\s+prompt|cmd|run\s+(?:dialog|box|window))\b`),
  new RegExp(SENTENCE + EN_LEAD + String.raw`(?:press|hit|use)\s+(?:the\s+)?(?:win(?:dows)?(?:\s+key)?\s*\+\s*[rx]\b|⊞)`),
  new RegExp(SENTENCE + EN_LEAD + String.raw`(?:copy|paste|run|execute|type|enter|input|insert)(?:\s+(?:and|&)\s+(?:paste|run|execute))?\s+(?:[\w'-]+\s+){0,3}?(?:this|these|the\s+following|following|below|command|commands|script|code|line|snippet|powershell|pwsh|terminal|cmd)\b`),
  /^\s*(?:#{1,6}\s*)?(?:\*\*|__)?(?:fix|solution|workaround|resolution|quick\s+fix)(?:\*\*|__)?\s*:/,
  new RegExp(SENTENCE + HE_LEAD + String.raw`(?:תפתחו|פתחו|תפתח|פתח|תריצו|הריצו|תריץ|הרץ|תדביקו|הדביקו|תדביק|הדבק|תעתיקו|העתיקו|תעתיק|העתק|תקלידו|הקלידו|תקליד|הקלד|תלחצו|לחצו|תלחץ|לחץ)(?:\s+ו\S+)?\s+(?:\S+\s+){0,2}?(?:powershell|pwsh|פאוורשל|פאוור\s*של|ה?טרמינל|cmd|שורת\s+הפקודה|ה?פקוד|ה?סקריפט|ה?קוד(?![\u0590-\u05ff])|זה(?![\u0590-\u05ff])|win|חלונות)`),
  /^\s*(?:#{1,6}\s*)?(?:\*\*|__)?(?:ה?פתרון|ה?תיקון|עקיפה)(?:\*\*|__)?\s*:/,
];

// "Not malware", "no virus", "לא וירוס": a denial is not a warning.
const DENIAL = new RegExp([
  String.raw`\b(?:not|no|isn'?t|aren'?t|wasn'?t|nothing|false|without)\s+(?:\w+\s+){0,2}?(?:malicious|malware|phishing|scam|virus|trojan|stealer|backdoor|suspicious|dangerous|harmful|spam|fake)\b`,
  String.raw`(?:לא|אין|אינו|אינה|איננו|ללא)\s+(?:\S+\s+)?(?:\S*(?:זדוני|נוזק|וירוס|הונאה|ספאם|חשוד|מסוכ[ןנ]))`,
].join('|'), 'g');

// Words of someone reporting or warning about the command.
const WARN = [
  /\b(?:do\s+not|don'?t|dont|never|avoid)\s+(?:\w+\s+){0,2}?(?:run|paste|execute|copy|use|try|follow|open|click)\b/,
  /\bnot\s+(?:a|the)\s+(?:real\s+|valid\s+|legit(?:imate)?\s+)?(?:fix|solution)\b/,
  /\b(?:malicious|malware|phishing|scam|scammer|virus|trojan|(?:info)?stealer|backdoor|suspicious|dangerous|harmful|compromised|spam|spammer|fake|beware|infected)\b/,
  /(?:^|\s)warning\s*[:!]|\u26a0/,
  /\breported\s+(?:this|the|that|their)\s+(?:account|user|comment|post)\b|\breported\s+(?:it|them)\s+to\s+github\b/,
  /אזהרה|זהירות|זדוני|נוזק|וירוס|הונאה|תרמית|ספאם|חשוד|מסוכ[ןנ]|פישינג|דיווחתי|אל\s+ת(?:ריצו|ריץ|דביקו|דביק|עתיקו|עתיק|פעילו|פעיל)|לא\s+להריץ|אין\s+להריץ|אין\s+להדביק/,
];

function passesPrefilter(text) {
  const lower = String(text).toLowerCase();
  return PREFILTER_TOKENS.some((token) => lower.includes(token));
}

// Decides whether a comment or issue body is removed. The result never
// contains the text itself.
function classify(body) {
  if (typeof body !== 'string' || body.length === 0) return {remove: false, reason: 'empty'};
  const text = body.slice(0, MAX_BODY);
  if (!passesPrefilter(text)) return {remove: false, reason: 'no-keyword'};
  const rule = findCommand(text);
  if (!rule) return {remove: false, reason: 'no-command'};
  const prose = authorProse(text);
  const instructions = prose.map((line) => line.replace(/"[^"\n]{0,300}"/g, ' '));
  const solicits = instructions.some((line) => SOLICIT.some((pattern) => pattern.test(line)));
  const warns = prose.map((line) => line.replace(DENIAL, ' '))
    .some((line) => WARN.some((pattern) => pattern.test(line)));
  // A warning that quotes the command stays, unless it also tells readers to run something.
  if (warns && !solicits) return {remove: false, rule, reason: 'warning'};
  return {remove: true, rule, reason: solicits ? 'instruction' : 'command'};
}

// ---------------------------------------------------------------------------
// GitHub event handling

const sha256 = (text) => crypto.createHash('sha256').update(String(text), 'utf8').digest('hex');
const isId = (value) => Number.isSafeInteger(value) && value > 0;
const isPerson = (user) => !!user && user.type === 'User' && isId(user.id) &&
  typeof user.login === 'string' && !user.login.toLowerCase().endsWith('[bot]');
const sameTime = (left, right) => typeof left === 'string' && typeof right === 'string' &&
  Number.isFinite(Date.parse(left)) && Date.parse(left) === Date.parse(right);

// The comment or issue an event is about, or {skip} with the reason. Only an
// untrusted person's own new or edited text is considered: never a bot, a
// maintainer, or someone else's edit of it.
function eventTarget(context) {
  const {action, comment, issue, sender} = context.payload || {};
  let target;
  if (context.eventName === 'issue_comment' && (action === 'created' || action === 'edited')) {
    target = {kind: 'comment', item: comment};
  } else if (context.eventName === 'issues' && (action === 'opened' || action === 'edited')) {
    target = {kind: 'issue', item: issue};
  } else {
    return {skip: 'not a new or edited comment or issue'};
  }
  const {item} = target;
  if (!item || !isId(item.id) || !issue || !isId(issue.number)) return {skip: 'incomplete event'};
  if (!isPerson(item.user) || !isPerson(sender)) return {skip: 'author or sender is not a person'};
  if (sender.id !== item.user.id) return {skip: 'edited by someone other than the author'};
  if (!UNTRUSTED_ASSOCIATIONS.includes(item.author_association)) return {skip: 'author has repository access'};
  if (typeof item.body !== 'string') return {skip: 'no text'};
  return {
    kind: target.kind,
    id: item.id,
    number: issue.number,
    author: {id: item.user.id, login: item.user.login},
    association: item.author_association,
    body: item.body,
    updatedAt: item.updated_at,
  };
}

function isGone(error) {
  return error && (error.status === 404 || error.status === 410);
}

// Re-reads the item and accepts it only if it is still the author's untrusted
// text exactly as the event described it.
async function readUnchanged(github, repo, target) {
  let data;
  try {
    ({data} = target.kind === 'comment'
      ? await github.rest.issues.getComment({...repo, comment_id: target.id})
      : await github.rest.issues.get({...repo, issue_number: target.number}));
  } catch (error) {
    if (isGone(error)) return {stale: 'it no longer exists'};
    throw error;
  }
  if (!data || data.id !== target.id || !isPerson(data.user) || data.user.id !== target.author.id) {
    return {stale: 'its author changed'};
  }
  if (!UNTRUSTED_ASSOCIATIONS.includes(data.author_association)) return {stale: 'its author now has repository access'};
  if (typeof data.body !== 'string' || sha256(data.body) !== sha256(target.body)) return {stale: 'its text changed'};
  // An issue's updated_at also moves for labels and comments; its body is compared above.
  if (target.kind === 'comment' && !sameTime(data.updated_at, target.updatedAt)) return {stale: 'it was edited'};
  if (target.kind === 'issue' && data.pull_request) return {stale: 'it is a pull request'};
  return {data};
}

// Entry point for actions/github-script. Returns what was done; on removal it
// also sets the author_id/author_login outputs for a later step (for example
// blocking the account, which is not done here).
async function run({github, context, core}) {
  const target = eventTarget(context);
  if (target.skip) {
    core.info(`Nothing to check: ${target.skip}.`);
    return {action: 'none', reason: target.skip};
  }
  const where = target.kind === 'comment' ? `comment ${target.id} on #${target.number}` : `issue #${target.number}`;
  const verdict = classify(target.body);
  if (!verdict.remove) {
    core.info(`Kept ${where}: ${verdict.reason}.`);
    return {action: 'none', reason: verdict.reason};
  }

  const repo = {owner: context.repo.owner, repo: context.repo.repo};
  const current = await readUnchanged(github, repo, target);
  if (current.stale) {
    core.notice(`Left ${where} alone because ${current.stale} since the event; a later event rechecks it.`);
    return {action: 'none', reason: 'changed'};
  }
  const recheck = classify(current.data.body);
  if (!recheck.remove) {
    core.info(`Kept ${where} after rereading it: ${recheck.reason}.`);
    return {action: 'none', reason: recheck.reason};
  }

  const hash = sha256(current.data.body);
  if (target.kind === 'comment') {
    try {
      await github.rest.issues.deleteComment({...repo, comment_id: target.id});
    } catch (error) {
      if (!isGone(error)) throw error;
      core.notice(`Comment ${target.id} on #${target.number} was already deleted.`);
      return {action: 'none', reason: 'gone'};
    }
  } else {
    const update = {...repo, issue_number: target.number, body: REMOVED_ISSUE_BODY,
      state: 'closed', state_reason: 'not_planned'};
    if (classify(current.data.title).remove) update.title = REMOVED_ISSUE_TITLE;
    await github.rest.issues.update(update);
    if (!current.data.locked) {
      await github.rest.issues.lock({...repo, issue_number: target.number, lock_reason: 'spam'});
    }
  }

  const action = target.kind === 'comment' ? 'deleted-comment' : 'closed-issue';
  // Never log the text: it is the command readers must not copy.
  core.warning(`${action === 'deleted-comment' ? 'Deleted' : 'Replaced the body of, closed and locked'} ${where} ` +
    `by @${target.author.login} (user ID ${target.author.id}, ${target.association}); ` +
    `rule ${recheck.rule}; text SHA-256 ${hash}.`);
  core.setOutput('removed', 'true');
  core.setOutput('author_id', String(target.author.id));
  core.setOutput('author_login', target.author.login);
  return {action, rule: recheck.rule, author: target.author, sha256: hash};
}

module.exports = {
  UNTRUSTED_ASSOCIATIONS, PREFILTER_TOKENS, MAX_BODY, REMOVED_ISSUE_BODY, REMOVED_ISSUE_TITLE,
  classify, findCommand, passesPrefilter, eventTarget, run, sha256,
};
