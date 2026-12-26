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
// describe exactly what the workflow does. '`', '^', '[char' and '&#' cover
// PowerShell escapes, cmd escapes, character codes and HTML entities; text
// with none of them is never detected.
const PREFILTER_TOKENS = Object.freeze([
  'iex', 'invoke-', 'irm', 'iwr', 'curl', 'wget', 'download', 'webclient', 'httpclient', 'webrequest',
  'scriptblock', 'mshta', 'powershell', 'pwsh', 'enc', '[char', '`', '^', '&#',
]);

// GitHub stores at most 65536 characters in a comment or issue body.
const MAX_BODY = 65536;
// The first MAX_BODY characters (code points, so astral characters such as
// emoji count once) of a text.
function clip(text) {
  if (text.length <= MAX_BODY) return text;
  let units = 0;
  for (let points = 0; points < MAX_BODY && units < text.length; points++) {
    const unit = text.charCodeAt(units);
    const low = text.charCodeAt(units + 1);
    units += unit >= 0xd800 && unit <= 0xdbff && low >= 0xdc00 && low <= 0xdfff ? 2 : 1;
  }
  return text.slice(0, units);
}
// A text whose own words, outside code, number at most this many is "just the command".
const FEW_WORDS = 5;
// How far after `$v = <download>` a later `iex $v` is looked for.
const VARIABLE_REACH = 2000;

// Hosts of widely used installers whose documented one-liner is
// `irm <host> | iex` or `curl <host> | sh`. A contributor mentioning one in
// their own prose is not removed (see classify). Subdomains match too. Hosts
// where anyone can publish (github.com, raw.githubusercontent.com, gist...) are
// deliberately absent.
const KNOWN_INSTALLER_HOSTS = Object.freeze([
  'scoop.sh', 'chocolatey.org', 'rustup.rs', 'astral.sh', 'bun.sh', 'pnpm.io',
  'get.docker.com', 'dot.net', 'dotnet.microsoft.com', 'aka.ms', 'ohmyposh.dev', 'starship.rs',
  'python-poetry.org', 'sdkman.io', 'nixos.org', 'volta.sh', 'chezmoi.io',
]);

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
    .replace(/&(quot|apos|lt|gt|amp|nbsp|ensp|emsp|thinsp);/gi, (whole, name) =>
      ({quot: '"', apos: "'", lt: '<', gt: '>', amp: '&'})[name.toLowerCase()] ?? ' ');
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

// Runs of spaces and tabs as one space: PowerShell does not care, and no
// pattern then has a long run to try splitting (see the regression tests).
const collapseSpaces = (text) => text.replace(/[^\S\n]+/g, ' ');

// A quoted literal without quotes or line breaks inside, and a list of them.
const LITERAL = String.raw`(['"])([^'"\n]{0,300})\1`;
const QUOTED = String.raw`(?:'[^'"\n]{0,100}'|"[^'"\n]{0,100}")`;
const QUOTED_LIST = String.raw`${QUOTED}(?:\s*,\s*${QUOTED}){0,60}`;
const CHAR_CODE = String.raw`(?:0x[0-9a-f]{1,4}|\d{1,5})`;

const listItems = (list) => [...list.matchAll(/'([^'"\n]*)'|"([^'"\n]*)"/g)].map((item) => item[1] ?? item[2]);
const quoteList = (chars) => `(${chars.map((char) => `'${char}'`).join(',')})`;
const safeChar = (char) => !!char && !/['"\n]/.test(char);

// Automatic variables whose characters are indexed to spell a command name,
// as in `$ShellId[1]+$ShellId[13]+'x'` or `$env:comspec[4,15,25]-join''`.
const AUTOMATIC_STRINGS = Object.freeze({
  'shellid': 'Microsoft.PowerShell',
  'env:comspec': 'C:\\Windows\\system32\\cmd.exe',
  'pshome': 'C:\\Windows\\System32\\WindowsPowerShell\\v1.0',
  'verbosepreference': 'SilentlyContinue',
});
const AUTOMATIC_INDEX = /\$\{?(shellid|env:comspec|pshome|verbosepreference)\}?(?:\s*\.\s*tostring\(\s*\))?\s*\[\s*(\d{1,3}(?:\s*,\s*\d{1,3}){0,15})\s*\]/gi;

// Undoes the string tricks used to hide a command name or a host from a
// keyword search: backtick and caret escapes, [char] codes, indexed automatic
// variables, 'a'+'b', "{0}{1}" -f and -join. Only literal strings are
// combined; nothing is evaluated.
function deobfuscate(text) {
  // A backtick at a line end continues the statement on the next line.
  let out = text.replace(/(?<!`)`\n/g, ' ').replace(/`/g, '').replace(/(?<=\w)\^+(?=\w)/g, '')
    .replace(AUTOMATIC_INDEX, (whole, name, indexes) => {
      const value = AUTOMATIC_STRINGS[name.toLowerCase()];
      const chars = indexes.split(',').map((index) => value[Number(index)]);
      if (!chars.every(safeChar)) return whole;
      return chars.length === 1 ? `'${chars[0]}'` : quoteList(chars);
    });
  // Each round at least halves a chain of joined literals; stop when nothing changes.
  for (let round = 0; round < 24; round++) {
    const before = out;
    out = out
      .replace(new RegExp(String.raw`\[char\s*\[\s*\]\s*\]\s*@?\(\s*(${CHAR_CODE}(?:\s*,\s*${CHAR_CODE}){0,60})\s*\)`, 'gi'),
        (whole, codes) => {
          const chars = codes.split(',').map((code) => codePoint(Number(code.trim()), ''));
          return chars.every(safeChar) ? quoteList(chars) : whole;
        })
      .replace(new RegExp(String.raw`\[char\]\s*(?:\(\s*)?(${CHAR_CODE})\s*\)?`, 'gi'), (whole, code) => {
        const char = codePoint(Number(code), '');
        return safeChar(char) ? `'${char}'` : whole;
      })
      .replace(new RegExp(String.raw`${LITERAL}\s*\+\s*(['"])([^'"\n]{0,300})\3`, 'g'),
        (whole, q1, left, q2, right) => `'${left}${right}'`)
      .replace(new RegExp(String.raw`${LITERAL}\s*-f\s*((?:(['"])[^'"\n]{0,200}\4\s*,\s*){0,15}(['"])[^'"\n]{0,200}\5)`, 'gi'),
        (whole, quote, template, args) => {
          const values = [...args.matchAll(/(['"])([^'"\n]*)\1/g)].map((arg) => arg[2]);
          const value = collapseSpaces(template.replace(/\{(\d{1,2})\}/g, (slot, index) => values[index] ?? slot));
          // A format string that repeats its arguments into a long text spells
          // no command; leaving it bounds the text at about twice its size.
          return value.length > Math.max(2 * whole.length, 600) ? whole : `'${value}'`;
        })
      // ('i','e')+'x' -> ('i','e','x')
      .replace(new RegExp(String.raw`\(\s*(${QUOTED}(?:\s*,\s*${QUOTED}){1,60})\s*\)\s*\+\s*(${QUOTED})`, 'g'),
        (whole, list, last) => `(${list},${last})`)
      // ('i','e','x') -join ''
      .replace(new RegExp(String.raw`\(\s*(${QUOTED_LIST})\s*\)\s*-join\s*(?:''|"")`, 'gi'),
        (whole, list) => `'${listItems(list).join('')}'`)
      // -join ('i','e','x') and [string]::join('', ('i','e','x'))
      .replace(new RegExp(String.raw`-join\s*\(\s*(${QUOTED_LIST})\s*\)`, 'gi'),
        (whole, list) => `'${listItems(list).join('')}'`)
      .replace(new RegExp(String.raw`\[string\]\s*::\s*join\s*\(\s*(?:''|"")\s*,\s*(?:\(\s*)?(${QUOTED_LIST})\s*(?:\)\s*)?\)`, 'gi'),
        (whole, list) => `'${listItems(list).join('')}'`);
    if (out === before) break;
  }
  return out;
}

// ---------------------------------------------------------------------------
// Commands

// Command names that run text as code (iex) or download it (irm, iwr).
const COMMAND_NAMES = Object.freeze([
  ['iex', 'iex'], ['invoke-expression', 'iex'],
  ['irm', 'irm'], ['invoke-restmethod', 'irm'],
  ['iwr', 'iwr'], ['invoke-webrequest', 'iwr'], ['curl', 'iwr'], ['wget', 'iwr'],
]);

// The command a name or a `gcm` wildcard such as `i*x` resolves to, or null.
function resolveName(name) {
  const lower = name.toLowerCase().replace(/\*+/g, '*');
  const pattern = new RegExp(`^${lower.replace(/\*/g, '[\\w-]*').replace(/\?/g, '[\\w-]')}$`);
  const found = COMMAND_NAMES.find(([command]) => pattern.test(command));
  return found ? found[1] : null;
}

const LOOKUP = String.raw`(?:gcm|get-command|gal|get-alias)\s+(?:-name\s+)?['"]?([\w*?-]{1,40})['"]?`;
const INVOKE_LOOKUP = new RegExp(String.raw`[&.]\s*(?:\(\s*)?${LOOKUP}\s*\)?`, 'gi');
const INVOKE_LITERAL = /[&.]\s*(?:\(\s*)?['"]([\w-]{1,40})['"]\s*\)?/gi;
const SCRIPT_RUNNER = new RegExp(String.raw`\[scriptblock\]\s*::\s*create\s*\(` +
  String.raw`|\$executioncontext\s*\.\s*invokecommand\s*\.\s*(?:invokescript|newscriptblock)\s*\(`, 'gi');
const NAME_VARIABLE = new RegExp(String.raw`\$(\w{1,40})\s*=\s*(?:(?:\(\s*)?${LOOKUP}|['"]([\w-]{1,40})['"])`, 'gi');
const NAME_ALIAS = /(?:set-alias|new-alias|sal|nal)\s+(?:-name\s+)?['"]?(\w{1,40})['"]?\s+(?:-value\s+)?['"]?([\w-]{1,40})['"]?/gi;

// Rewrites every indirect way of calling iex, irm or iwr as the plain name:
// `& (gcm i*x)`, `.('iex')`, `& $v` after `$v = 'iex'`, an alias of iex, and
// `[scriptblock]::Create(` or `$ExecutionContext.InvokeCommand.InvokeScript(`
// (both become `iex (`).
function canonicalize(text) {
  const variables = new Map();
  const aliases = new Map();
  for (const match of text.matchAll(NAME_VARIABLE)) {
    const command = resolveName(match[2] ?? match[3]);
    if (command && variables.size < 20) variables.set(match[1].toLowerCase(), command);
  }
  for (const match of text.matchAll(NAME_ALIAS)) {
    const command = resolveName(match[2]);
    if (command && aliases.size < 20 && !resolveName(match[1])) aliases.set(match[1].toLowerCase(), command);
  }
  let out = text
    .replace(INVOKE_LOOKUP, (whole, name) => { const command = resolveName(name); return command ? ` ${command} ` : whole; })
    .replace(INVOKE_LITERAL, (whole, name) => { const command = resolveName(name); return command ? ` ${command} ` : whole; })
    .replace(SCRIPT_RUNNER, ' iex (');
  if (variables.size) {
    out = out.replace(new RegExp(String.raw`[&.]\s*\$(${[...variables.keys()].join('|')})\b`, 'gi'),
      (whole, name) => ` ${variables.get(name.toLowerCase())} `);
  }
  if (aliases.size) {
    out = out.replace(new RegExp(String.raw`(?<![\w$.\/:'"-])(${[...aliases.keys()].join('|')})(?![\w'"-])`, 'gi'),
      (whole, name) => ` ${aliases.get(name.toLowerCase())} `);
  }
  return out;
}

// Something that runs text as PowerShell code.
const EXE = String.raw`(?<![\w$.\/:-])(?:iex|invoke-expression)(?![\w-]|\.[a-z])`;
// Something that returns downloaded text.
const DL = String.raw`(?:(?<![\w$.\/:-])(?:irm|iwr|curl|wget|invoke-restmethod|invoke-webrequest)(?:\.exe)?(?![\w-]|\.[a-z])` +
  String.raw`|\.(?:downloadstring|downloaddata|openread|getstringasync|getbytearrayasync)\s*\(` +
  String.raw`|\[(?:system\.)?net\.(?:http)?webrequest\]\s*::\s*create\s*\()`;
// What may stand between `iex` and the download that is its argument:
// brackets, `$(`, casts and static calls (`[Net.WebClient]::new()`),
// `New-Object Net.WebClient` and a variable.
const ARGUMENT_PREFIX = String.raw`(?:[\s($"@{&]|-command\b|\$[\w:]{1,40}|\[[\w.]{1,80}\](?:\s*::\s*[\w.]{1,40}\s*\((?:\s*\)){0,2})?|new-object\s+[\w.]{1,80}\s*\)?){0,16}`;
const OPENS_ARGUMENT = String.raw`(?:\s+-command)?\s*(?:[($"@{]|\$\w)`;
// What may stand between a runner and its argument: up to four switches
// (`-C`, `-Command:`, `-Verbose`, `-ErrorAction Stop`, `-ea 0`,
// `-ErrorAction:Stop`, `-OutBuffer:1`) and block comments (`<# #>`). Each part
// starts with `-` or `<#`, so the parts never overlap.
const SWITCH_WORD = String.raw`(?:[a-z]\w{0,20}|\d{1,10}|'\w{0,20}'|"\w{0,20}")(?![\w:])`;
const RUNNER_SWITCHES = String.raw`(?:\s*(?:<#(?:[^#\n]|#(?!>)){0,100}#>|-[a-z]\w{0,30}(?::(?:${SWITCH_WORD})?|\s+${SWITCH_WORD})?)){0,4}`;
// A POSIX shell, by name or path (`/bin/bash`, `/usr/bin/sh`).
const POSIX_SHELL = String.raw`(?:\/(?:usr\/(?:local\/)?)?bin\/)?(?:ba|z|da|k)?sh(?![\w-])`;
// What a download can be piped into to run it, a POSIX shell also under
// `sudo` (`| sudo -E bash -`, `| sudo -u root sh`).
const RUNNER = String.raw`(?:(?:%|foreach-object|foreach)\s*\{\s*)?(?:${EXE}|(?:powershell|pwsh|cmd)(?:\.exe)?(?![\w-])|` +
  String.raw`(?:sudo(?:\s+-[\w-]{1,20}(?:\s+\w{1,20})?){0,4}\s+)?${POSIX_SHELL})`;

const FLOWS = [
  // irm host | iex, (New-Object Net.WebClient).DownloadString(u) | % { iex $_ }, curl u | sh
  new RegExp(String.raw`${DL}(?=[\s(]*[^\s|(])[^\n;]{0,400}?\|\s*${RUNNER}`, 'gi'),
  // iex (irm host), iex ((New-Object Net.WebClient).DownloadString(u)), [scriptblock]::Create((irm u)),
  // iex -Command:(irm host), iex -ErrorAction Stop <# #> (irm host)
  new RegExp(String.raw`${EXE}${RUNNER_SWITCHES}(?=${OPENS_ARGUMENT})${ARGUMENT_PREFIX}${DL}`, 'gi'),
  // powershell -c (irm u), started from PowerShell: the download becomes the command
  new RegExp(String.raw`(?<![\w-])(?:powershell|pwsh)(?:\.exe)?(?![\w-])[^\n|;]{0,120}?\s[-/]c(?:o(?:m(?:m(?:a(?:n(?:d)?)?)?)?)?)?\s+"?\$?\([\s(]*${DL}`, 'gi'),
  // bash -c "$(curl -fsSL u)", sh -c "$(wget -qO- u)", bash <(curl -fsSL u)
  new RegExp(String.raw`(?<![\w-])(?:ba|z|da|k)?sh(?![\w-])(?:\s+-[a-z]{1,10}){0,4}\s+(?:['"]?\$\(|<\()\s*${DL}`, 'gi'),
];
const DOWNLOAD = new RegExp(DL, 'gi');
// $v = ... (or +=); a statement with a download in it that is assigned to a
// variable which a later statement runs (`$v = irm …` ... `iex $v`).
const ASSIGNMENT = /\$(\w{1,40})\s*\+?=(?!=)\s*/g;
// A statement that runs text: `iex` and its argument, or what is piped into a
// runner. Every variable in it counts as run (`iex ($a + $b)`, `"$a$b" | iex`).
const RUN_ARGUMENT = new RegExp(String.raw`${EXE}([^\n;|]{0,300})`, 'gi');
const PIPE_RUN = new RegExp(String.raw`\|\s*${RUNNER}`, 'gi');
// PowerShell started with a variable as its command: `powershell -c $v`,
// `pwsh -Command "$v"` or `powershell $v`.
const SHELL_RUN = new RegExp(String.raw`(?<![\w-])(?:powershell|pwsh)(?:\.exe)?(?![\w-])` +
  String.raw`(?:[^\n|;]{0,120}?\s[-/]c(?:o(?:m(?:m(?:a(?:n(?:d)?)?)?)?)?)?:?)?\s*("?\$[^\n;|]{0,300})`, 'gi');
const VARIABLE = /\$\{?(\w{1,40})/g;

// mshta runs an HTML application straight from a URL.
const REMOTE_HTA = /(?<![\w-])mshta(?:\.exe)?['"]?\s+['"]?(?:https?:|\\\\|vbscript:|javascript:|[\w-]{1,63}(?:\.[\w-]{1,63}){1,10}\/)/gi;
// msiexec installs, silently, a package straight from a URL.
const REMOTE_MSI = /(?<![\w-])msiexec(?:\.exe)?(?![\w-])[^\n]{0,300}/gi;
const MSI_QUIET = /(?:^|\s)[/-](?:q[nbrf]?\+?-?|quiet|passive)(?=\s|$)/i;
const MSI_URL = /(?:^|\s)[/-](?:i|package|a|update|fa)\s+['"]?(?:https?|ftp):\/\//i;

// powershell -EncodedCommand <base64>; PowerShell accepts any prefix of the
// parameter name, '-' or '/', and requires UTF-16LE text.
const ENCODED = /(?<![\w-])[-/](?:e|ec|en|enc|enco|encod|encode|encoded|encodedc|encodedco|encodedcom|encodedcomm|encodedcomma|encodedcomman|encodedcommand)['"]?\s+['"]?([A-Za-z0-9+/]{24,20000}={0,2})(?![A-Za-z0-9+/=])/gi;
// Anything that reaches the network, for the decoded text of an encoded command.
const NETWORK = new RegExp(String.raw`${DL}|start-bitstransfer|\.downloadfile\s*\(|\b(?:https?|ftp):\/\/|\\\\[\w.-]+[@\\]`, 'i');

// The most commands judged: commands that read the same hosts the same way
// count once. A text with more counts as reaching an unknown host.
const MAX_SPANS = 100;
// The most characters of commands read, repeats included: this bounds the
// work. A text with more counts as reaching an unknown host.
const MAX_READ = 200000;
// The longest command read for its hosts; a longer one counts as reaching an unknown host.
const SPAN = 2000;

// The command from `index` to the end of its statement: past `end` to the end
// of that line, or of a later line while a bracket opened before `end` is
// still open. Callers pass the end of what is the command's own: the match
// that found it, or for an assignment its whole statement. A bracket opened in the
// prose after that (`... | iex :(`) does not carry the statement onto later
// lines. `cut` is set when the statement runs past SPAN characters.
function spanAt(text, index, end) {
  const limit = Math.min(text.length, index + SPAN);
  let depth = 0;
  // The lowest depth since the match ended: above 0 while a bracket of the match is open.
  let own = 0;
  for (let at = index; at < limit; at++) {
    if (at === end) own = depth;
    const char = text[at];
    if (char === '(' || char === '{') depth++;
    else if ((char === ')' || char === '}') && depth > 0) {
      depth--;
      if (at >= end) own = Math.min(own, depth);
    } else if (char === '\n' && at >= end && own === 0) {
      return {text: text.slice(index, at), cut: false};
    }
  }
  return {text: text.slice(index, limit), cut: limit < text.length};
}

// Collects the commands found with what the decision reads of each: its
// hosts, whether every download in it is given a plain address, and whether
// it was cut. Commands that read the same (the written and the rendered view
// of one command, or one installer's line repeated) are kept once, at most
// MAX_SPANS of them from at most MAX_READ characters of commands; the rule of
// the first one names the result. `add` returns false, and sets `cut`, once it
// is full.
function collector() {
  const found = {rule: null, spans: [], cut: false};
  const read = new Set();
  const judged = new Set();
  let chars = 0;
  found.add = (rule, span) => {
    chars += span.text.length;
    if (found.cut || chars > MAX_READ) {
      found.cut = true;
      return false;
    }
    if (read.has(span.text)) return true;
    read.add(span.text);
    const hosts = [...new Set(hostsIn(span.text))].sort();
    const literal = literalDownloads(span.text);
    const key = `${span.cut} ${literal} ${hosts.join(' ')}`;
    if (!judged.has(key)) {
      if (found.spans.length >= MAX_SPANS) {
        found.cut = true;
        return false;
      }
      judged.add(key);
      found.spans.push({text: span.text, cut: span.cut, hosts, literal});
    }
    found.rule = found.rule || rule;
    return true;
  };
  return found;
}

const matchSpan = (text, match) => spanAt(text, match.index, match.index + match[0].length);

// The first index in the sorted `list` at or after `value`.
function firstFrom(list, value) {
  let low = 0;
  let high = list.length;
  while (low < high) {
    const mid = (low + high) >> 1;
    if (list[mid] < value) low = mid + 1;
    else high = mid;
  }
  return low;
}

// Where the string that opens at `at` closes, before `limit`, or -1: a
// here-string (`@'` or `@"` at the end of a line) runs to `'@` or `"@` at the
// start of a line, another string to its closing quote (backtick escapes are
// already undone; a doubled quote reads as two strings, which ends the same).
// A quote opens a string only at the start of a word, so an apostrophe in
// prose ("don't") opens none. Once a kind of string is found unclosed (in
// `unclosed`), no later one of that kind can close.
function stringEnd(text, at, limit, unclosed) {
  const here = text[at] === '@' && /^@(['"])[ \t]*\r?\n/.exec(text.slice(at, at + 40));
  const kind = here ? `@${here[1]}` : text[at];
  if (unclosed.has(kind) || (!here && (kind === '@' || /[\w$]/.test(text[at - 1] || '')))) return -1;
  for (let close = at + (here ? here[0].length - 1 : 1); close < limit; close++) {
    if (here ? text[close] === '\n' && text[close + 1] === here[1] && text[close + 2] === '@'
      : text[close] === kind) return here ? close + 2 : close;
  }
  unclosed.add(kind);
  return -1;
}

// Where the statement starting at `index` ends: the first `;` or line end at
// or after `from` outside the brackets and strings it opened, at most SPAN
// characters on.
function statementEnd(text, index, from) {
  const limit = Math.min(text.length, index + SPAN);
  const unclosed = new Set();
  let depth = 0;
  for (let at = index; at < limit; at++) {
    const char = text[at];
    if (char === "'" || char === '"' || char === '@') {
      const close = stringEnd(text, at, limit, unclosed);
      if (close !== -1) at = close;
    } else if (char === '(' || char === '{') depth++;
    else if ((char === ')' || char === '}') && depth > 0) depth--;
    else if ((char === ';' || char === '\n') && depth === 0 && at >= from) return at;
  }
  return limit;
}

// A quoted string on one line, where a `;` does not end the statement.
const QUOTED_RUN = /'[^'\n]*'|"[^"\n]*"/g;

function addFlows(text, found) {
  // A `;` inside a quoted argument (`-UserAgent "a;b"`) does not end a
  // pipeline; the masked text has the same length, so its indexes hold.
  const masked = text.replace(QUOTED_RUN, (quoted) => quoted.replace(/;/g, ' '));
  for (const pattern of FLOWS) {
    for (const match of masked.matchAll(pattern)) {
      if (!found.add('download-execute', matchSpan(text, match))) return;
    }
  }
  // A download stored in a variable that a later statement runs.
  const runs = new Map();
  const ran = (segment, index) => {
    for (const variable of segment.matchAll(VARIABLE)) {
      const name = variable[1].toLowerCase();
      if (!runs.has(name)) runs.set(name, []);
      runs.get(name).push(index);
    }
  };
  for (const match of text.matchAll(RUN_ARGUMENT)) ran(match[1], match.index);
  for (const match of text.matchAll(SHELL_RUN)) ran(match[1], match.index);
  for (const match of text.matchAll(PIPE_RUN)) {
    // What is piped: back to the start of the statement, at most 300 characters.
    const before = text.slice(Math.max(0, match.index - 300), match.index);
    ran(before.slice(Math.max(before.lastIndexOf('\n'), before.lastIndexOf(';'), before.lastIndexOf('|')) + 1), match.index);
  }
  if (!runs.size) return;
  for (const list of runs.values()) list.sort((a, b) => a - b);
  const downloads = [...text.matchAll(DOWNLOAD)].map((match) => match.index);
  for (const match of text.matchAll(ASSIGNMENT)) {
    const list = runs.get(match[1].toLowerCase());
    if (!list) continue;
    const after = match.index + match[0].length;
    const run = list[firstFrom(list, after)];
    if (run === undefined || run - after > VARIABLE_REACH) continue;
    const download = downloads[firstFrom(downloads, after)];
    if (download === undefined || download >= match.index + SPAN) continue;
    const end = statementEnd(text, match.index, after);
    if (download >= end) continue;
    // The whole statement is the command's own, with the brackets opened for
    // the download's argument after the download (`$v = irm (`).
    if (!found.add('download-execute', spanAt(text, match.index, end))) return;
  }
}

// The decoded payload of an encoded command, if it is UTF-16LE text.
function decodeUtf16(base64) {
  const bytes = Buffer.from(base64, 'base64');
  if (bytes.length < 16) return null;
  const units = Math.floor(bytes.length / 2);
  let printable = 0;
  for (let i = 0; i < units; i++) {
    const unit = bytes.readUInt16LE(i * 2);
    if (unit === 9 || unit === 10 || unit === 13 || (unit >= 0x20 && unit < 0x7f) ||
        (unit >= 0xa0 && (unit < 0xd800 || unit > 0xdfff))) printable++;
  }
  return printable / units >= 0.9 ? bytes.subarray(0, units * 2).toString('utf16le') : null;
}

// Finds every command that downloads something and runs it, by every rule, so
// that a harmless command cannot stand in for a real one. Adds each (from
// where it starts to the end of its statement, after deobfuscation, see
// spanAt) to `found` (see collector). `depth` bounds nested decoding.
function detect(text, found, depth = 0) {
  const plain = canonicalize(collapseSpaces(deobfuscate(collapseSpaces(normalize(text)))));
  addFlows(plain, found);
  for (const match of plain.matchAll(REMOTE_HTA)) {
    if (found.cut || !found.add('remote-hta', matchSpan(plain, match))) return found;
  }
  for (const match of plain.matchAll(REMOTE_MSI)) {
    if (found.cut) return found;
    if (MSI_QUIET.test(match[0]) && MSI_URL.test(match[0])) found.add('remote-msi', matchSpan(plain, match));
  }
  if (depth > 1) return found;
  for (const match of plain.matchAll(ENCODED)) {
    if (found.cut) return found;
    const decoded = decodeUtf16(match[1]);
    if (decoded === null) continue;
    // Gesher's own diagnostics start PowerShell with an encoded local path, so
    // an encoded command counts only if it reaches the network.
    const inner = detect(decoded, collector(), depth + 1);
    if (inner.spans.length) {
      for (const span of inner.spans) found.add('encoded-command', span);
      if (inner.cut) found.cut = true;
      continue;
    }
    const plainInner = collapseSpaces(deobfuscate(normalize(decoded)));
    if (NETWORK.test(plainInner)) {
      found.add('encoded-command', {text: plainInner.slice(0, SPAN), cut: plainInner.length > SPAN});
    }
  }
  return found;
}

// Block elements end a line when rendered; other tags vanish.
const BLOCK_TAG = /<\/?(?:address|article|aside|blockquote|br|dd|details|div|dl|dt|figcaption|figure|footer|h[1-6]|header|hr|li|ol|p|pre|section|summary|table|tbody|td|tfoot|th|thead|tr|ul)(?=[\s\/>])[^<>]{0,1000}>/gi;
const INLINE_TAG = /<\/?[a-z][a-z0-9-]{0,30}(?=[\s\/>])[^<>]{0,1000}>/gi;

// The text roughly as GitHub renders it, for a command split by markup that
// the reader does not see: HTML comments and tags removed, Markdown backslash
// escapes undone and emphasis markers (`i**ex**`) dropped. It is read in
// addition to the source text, never instead of it.
function rendered(text) {
  return stripBetween(text, '<!--', '-->', true, '')
    .replace(BLOCK_TAG, '\n')
    .replace(INLINE_TAG, '')
    .replace(/\\([!-/:-@[-`{-~])/g, '$1')
    .replace(/\*\*|__/g, '')
    .replace(/(?<=\w)[*_]+|[*_]+(?=\w)/g, '');
}

// The commands in the text as written and as rendered, or null. Both views are
// always read: a harmless command that only one of them shows (in an HTML
// comment, say) must not stand in for a real one that only the other shows.
// The rule is that of the first command found, written before rendered.
function detectAny(text) {
  const found = collector();
  detect(text, found);
  detect(rendered(text), found);
  return found.rule ? found : null;
}

// Returns the rule a text breaks, or null.
function findCommand(text) {
  const found = detectAny(clip(String(text)));
  return found ? found.rule : null;
}

// A host without a scheme, after a quote, a bracket or a download command and its switches.
const BARE_HOST = new RegExp(String.raw`(?:['"(]|(?<![\w-])(?:irm|iwr|curl|wget|invoke-restmethod|invoke-webrequest|mshta)` +
  String.raw`(?:\.exe)?\s+(?:-{1,2}[\w-]{1,30}\s+){0,6})` +
  String.raw`((?:[a-z0-9][a-z0-9-]{0,62}\.){1,10}[a-z][a-z0-9-]{1,62})(?=[\/'":)\s|;,]|$)`, 'gi');

// Hosts a command reaches: URL hosts, UNC hosts, and a bare host given to a
// download command or written as a quoted string.
function hostsIn(span) {
  const hosts = new Set();
  for (const match of span.matchAll(/\b[a-z][a-z0-9+.-]{0,9}:\/\/([^\s\/'"`)\]>?#\\|;]{1,300})/gi)) {
    hosts.add(match[1].replace(/^.*@/, '').replace(/:\d*$/, ''));
  }
  for (const match of span.matchAll(/\\\\([\w.-]{1,253})[@\\]/g)) hosts.add(match[1]);
  for (const match of span.matchAll(BARE_HOST)) hosts.add(match[1]);
  return [...hosts].map((host) => host.toLowerCase().replace(/\.$/, ''));
}

const isKnownInstaller = (host) => KNOWN_INSTALLER_HOSTS.some((known) => host === known || host.endsWith(`.${known}`));

// A method's argument written as one quoted string.
const QUOTED_ARGUMENT = /\s*(?:'([^'\n]{0,1000})'|"([^"$\n]{0,1000})")\s*\)/y;
// A download command's argument: a quoted string or a run of other characters.
const ARGUMENT_TOKEN = /'[^']*'|"[^"]*"|[^\s'"]+/g;

// A switch that carries no address of its own: a PowerShell parameter or a
// cluster of short options (`-Method`, `-useb`, `-sSf`, `-qO-`), one whose
// value is the next argument (`-Uri:`, `--output=`), a single digit (`-4`), a
// long option (`--tlsv1.2`, `--retry`), `-` or `--`. Read as `-x` and its
// value, a cluster of letters names at most a host without a dot.
const PLAIN_SWITCH = /^-[a-z]+-?$|^-[a-z]+[:=]$|^--[a-z][\w-]*(?:\.\d+)*[:=]?$|^-\d$|^-+$/i;
// The value of `-Uri:value` or `--opt=value`.
const SWITCH_VALUE = /^-[\w-]*?[:=](.+)$/s;
// The most letters of a short-option cluster read before an attached value.
const MAX_CLUSTER = 30;
// A local path names no host: a drive-letter path (`C:\Temp\a.ps1`), or an
// absolute POSIX path (`/tmp/a.sh`) whose first part is a word without a dot,
// since `/host/a` may be read as `http:///host/a`.
const LOCAL_PATH = /^[a-z]:\\(?!\\)[^\\\/:*?"<>|@\n]*(?:\\[^\\\/:*?"<>|@\n]+)*\\?$|^\/[a-z_][\w-]{0,62}(?:\/[\w.-]*)*$/i;
// One address: an optional http(s) scheme, a host, a port and a path, and
// nothing else (no user, no second host, no space).
const ADDRESS = /^(?:https?:\/\/)?([a-z0-9-]{1,63}(?:\.[a-z0-9-]{1,63}){1,10})\.?(?::\d{1,5})?(?:[\/?#][^\s@\\]*)?$/i;
// Switches whose value is a user agent, which names no host: curl's `-A`,
// wget's `-U` (curl's proxy user), `--user-agent` for both (its value also
// after `=`), and for PowerShell's own commands `-UserAgent` and its prefixes
// from `-User` (its value also after `:`). Each is read case by case as the
// command reads it: in curl `-a` takes no value and `-User` is `-U ser`.
const NATIVE_AGENT = /^(?:-A|-U|--user-agent)$/;
const NATIVE_AGENT_VALUE = /^--user-agent=/;
const POWERSHELL_AGENT = /^-user(?:a(?:g(?:e(?:n(?:t)?)?)?)?)?$/i;
const POWERSHELL_AGENT_VALUE = /^-user(?:a(?:g(?:e(?:n(?:t)?)?)?)?)?:./i;
const POWERSHELL_DOWNLOAD = /^(?:irm|iwr|invoke-restmethod|invoke-webrequest)$/i;

// True when a value names no address, or exactly one whose host is a
// well-known installer's. A plain word (`Get`, `=https`) names none, nor does
// a number below 2^24 (`--retry 3`), which as an address is in 0.0.0.0/8 and
// reaches no host, nor a local path. Any other word with a dot, slash, colon,
// backslash or digit in it may be an address.
function installerValue(value) {
  if (!/\w/.test(value) || !/[.\/:\\\d]/.test(value) || /^\d{1,7}$/.test(value) || LOCAL_PATH.test(value)) return true;
  const url = ADDRESS.exec(value);
  return !!url && isKnownInstaller(url[1].toLowerCase());
}

// True when an argument of a download (its quotes removed) names no address
// other than a well-known installer's. A plain switch names none (see
// PLAIN_SWITCH). The value of `-Uri:value` or `--opt=value` is read after the
// first `:` or `=`. Any other switch is a cluster of short options with a
// value attached (`-xhost:80`, `-t3`, `-ehttp_proxy=host`): that value may
// start after any of its leading letters, so every such reading must name no
// address or an installer's. A bare IP address, a number from 2^24 up,
// `localhost:8080`, two addresses or an address with a user in it is not
// trusted.
function installerArgument(word) {
  if (PLAIN_SWITCH.test(word)) return true;
  if (!word.startsWith('-')) return installerValue(word);
  const value = SWITCH_VALUE.exec(word);
  if (value) return installerValue(value[1]);
  const letters = /^-([a-z]*)/i.exec(word)[1].length;
  if (letters === 0 || letters > MAX_CLUSTER) return false;
  for (let at = 2; at <= letters + 1 && at < word.length; at++) {
    if (!installerValue(word.slice(at))) return false;
  }
  return true;
}

// The words of a download command's arguments, as a shell joins them:
// quoted strings and other characters with no space between them make one
// word (`evil'scoop.sh'` is `evilscoop.sh`), with their quotes removed.
function argumentWords(text) {
  const words = [];
  let end = -1;
  for (const token of text.matchAll(ARGUMENT_TOKEN)) {
    const part = /^['"]/.test(token[0]) ? token[0].slice(1, -1) : token[0];
    if (token.index === end) words[words.length - 1] += part;
    else words.push(part);
    end = token.index + token[0].length;
  }
  return words;
}

// True when every download in a command is given a well-known installer's
// address as written: a method gets one quoted string, and a download command
// only switches, plain words and quoted strings up to the end of its command
// (`|`, `;`, `)`, `}` or the line end), each of them an installer's address
// or no address at all (see installerArgument). A variable, a subexpression,
// an array or splat, or a bracket (where `-replace`, `+`, `-f`, `-join` and
// indexing can build another host) makes the address unreadable, so the host
// that appears in it is not trusted. Arguments that several downloads share
// are read once.
function literalDownloads(span) {
  let checked = 0;
  for (const match of span.matchAll(DOWNLOAD)) {
    let at = match.index + match[0].length;
    if (match[0].endsWith('(')) {
      QUOTED_ARGUMENT.lastIndex = at;
      const argument = QUOTED_ARGUMENT.exec(span);
      if (!argument || !installerValue(argument[1] ?? argument[2])) return false;
      continue;
    }
    // Arguments already read for an earlier download end where these do.
    const from = Math.max(at, checked);
    for (at = from; at < span.length; at++) {
      const char = span[at];
      if ('\n|;)}'.includes(char)) break;
      if (char === "'" || char === '"') {
        const close = span.indexOf(char, at + 1);
        if (close === -1) return false;
        const inner = span.slice(at + 1, close);
        if (inner.includes('\n') || (char === '"' && inner.includes('$'))) return false;
        at = close;
      } else if ('$@({[],+'.includes(char)) {
        return false;
      }
    }
    // A user agent, the word after its switch or attached to it, names no
    // host (see NATIVE_AGENT).
    const powershell = POWERSHELL_DOWNLOAD.test(match[0]);
    let agent = false;
    for (const word of argumentWords(span.slice(from, at))) {
      if (agent) {
        agent = false;
        continue;
      }
      agent = NATIVE_AGENT.test(word) || (powershell && POWERSHELL_AGENT.test(word));
      const agentValue = NATIVE_AGENT_VALUE.test(word) || (powershell && POWERSHELL_AGENT_VALUE.test(word));
      if (!agent && !agentValue && !installerArgument(word)) return false;
    }
    checked = at;
  }
  return true;
}

// True when every command found reaches only hosts of well-known installers,
// each given as a plain address, and no command was left unread.
function knownInstallersOnly({spans, cut}) {
  return !cut && spans.every((span) =>
    !span.cut && span.literal && span.hosts.length > 0 && span.hosts.every(isKnownInstaller));
}

// True when a command found reaches a host other than a well-known installer,
// builds its address in a way not read here, is too long to read whole, or
// there were too many commands to read them all.
function reachesUnknownHost({spans, cut}) {
  return cut || spans.some((span) => span.cut || !span.literal || span.hosts.some((host) => !isKnownInstaller(host)));
}

// ---------------------------------------------------------------------------
// The author's own words: report, warning or instruction?

// Stands in for inline code in the author's words.
const CODE = '\uE000';

// Replaces each `open ... close` (case-insensitively) with `gap` in one pass.
// An opening that is never closed is left, or with `cutUnclosed` removes the
// rest of the text when it starts a line (as GitHub hides an unclosed comment
// block).
function stripBetween(text, open, close, cutUnclosed, gap = ' ') {
  const lower = text.replace(/[A-Z]/g, (char) => char.toLowerCase());
  let out = '';
  let from = 0;
  let closes = true;
  for (let at = lower.indexOf(open); at !== -1; at = lower.indexOf(open, at + open.length)) {
    if (at < from || (/\w$/.test(open) && /\w/.test(lower[at + open.length] || ''))) continue;
    const end = closes ? lower.indexOf(close, at + open.length) : -1;
    if (end !== -1) {
      out += text.slice(from, at) + gap;
      from = end + close.length;
      at = from - open.length;
      continue;
    }
    closes = false;
    if (cutUnclosed) {
      // Only spaces (at most three) between the line start and the opening.
      const tail = (out.slice(-4) + text.slice(Math.max(from, at - 4), at)).slice(-4);
      const lineStart = out.length + at - from <= 3 ? /^ *$/.test(tail) : /\n {0,3}$/.test(tail);
      if (lineStart) return `${out}${text.slice(from, at)}\n`;
    }
  }
  return out + text.slice(from);
}

// Lines the author wrote, as a reader sees them, lowercased: without fenced
// code and blockquotes (quoted from someone else), HTML comments, HTML tags
// and their attributes, small print (<sub>, <sup>, <small>), links and images
// (text and target), bare URLs, host names and @mentions. Inline code becomes CODE.
// With `quotes`, blockquoted lines are kept too (without their markers). With
// `render`, markup splits no word, as in rendered(): comments and inline tags
// vanish, block tags end a line, and backslash escapes and emphasis are undone;
// and a link's text is read, as the reader sees it (it is read only for
// instructions, so a warning cannot hide in a link).
function authorProse(text, {quotes = false, render = false} = {}) {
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
    const quoted = /^ {0,3}>/.test(line);
    if (quoted && !quotes) continue;
    // Inline code is shown as a quotation of the command, not as the author's words.
    kept.push((quoted ? line.replace(/^(?: {0,3}>)+/, '') : line).replace(/(`+)[^`\n]*?\1/g, ` ${CODE} `));
  }
  // Markup outside code: complete comments and HTML blockquotes, and a comment
  // block that starts a line and is never closed (GitHub hides the rest).
  let prose = stripBetween(kept.join('\n'), '<!--', '-->', true, render ? '' : ' ');
  if (!quotes) prose = stripBetween(prose, '<blockquote', '</blockquote>', false);
  prose = prose.replace(/<(sub|sup|small)\b[^<>]{0,1000}>[^<]{0,1000}<\/\1\s*>/gi, ' ');
  if (render) {
    prose = prose.replace(BLOCK_TAG, '\n').replace(INLINE_TAG, '')
      .replace(/\\([!-/:-@[-`{-~])/g, '$1')
      .replace(/(?<=\w)[*_]+|[*_]+(?=\w)/g, '');
  }
  return prose
    .replace(/<\/?[a-z][^<>]{0,1000}>|<![^<>]{0,1000}>/gi, ' ')
    .replace(/(!?)\[([^\[\]\n]{0,500})\](?:\([^()\n]{0,1000}\)|\[[^\[\]\n]{0,200}\])/g,
      (whole, image, label) => (render && !image ? ` ${label} ` : ' '))
    .replace(/^ {0,3}\[[^\[\]\n]{1,200}\]:[^\n]*/gm, ' ')
    .replace(/\b[a-z][a-z0-9+.-]{0,9}:\/\/[^\s<>]*/gi, ' ')
    .replace(/(?<![\w.-])(?:[\w-]{1,63}\.){1,10}[a-z]{2,24}(?![\w.-])(?:\/[^\s<>]*)?/gi, ' ')
    .replace(/(?<![\w@])@[\w-]{1,39}(?:\/[\w.-]{1,100})?/g, ' ')
    .replace(/\*\*|__/g, '')
    .toLowerCase()
    .split('\n');
}

// Command words that do not count as the author's own words.
const COMMAND_WORDS = new Set(['iex', 'irm', 'iwr', 'curl', 'wget', 'powershell', 'pwsh', 'cmd', 'sh', 'bash',
  'mshta', 'msiexec', 'invoke-expression', 'invoke-restmethod', 'invoke-webrequest', 'new-object', 'net', 'webclient']);

// The number of plain words in the author's own lines.
function wordCount(prose) {
  let count = 0;
  for (const token of prose.join(' ').split(/\s+/)) {
    const word = token.replace(/^[\s"'()[\]{}<>*_~.,!?:;]+|[\s"'()[\]{}<>*_~.,!?:;]+$/g, '');
    if (/^\p{L}[\p{L}\p{M}'-]{0,40}$/u.test(word) && !COMMAND_WORDS.has(word)) count++;
  }
  return count;
}

// A sentence starts at a line start, after punctuation or after inline code.
const SENTENCE = String.raw`(?:^\s*|[.!?:;)${CODE}]\s+)(?:(?:[-*+]|\d{1,2}[.)]|step\s*\d{1,2}(?:\s*[:.)-])?)\s*)?`;
const EN_LEAD = String.raw`(?:(?:please|pls|just|simply|then|now|first|next|finally|kindly|also|and|so|ok(?:ay)?|to\s+(?:fix|solve|resolve|repair)\s+(?:this|it|that|the\s+\w+)|you\s+(?:can|need\s+to|must|should|have\s+to)|try\s+to|try\s+and)[,:]?\s+){0,3}`;
const HE_LEAD = String.raw`(?:(?:אנא|נא|פשוט|ואז|עכשיו|קודם|בבקשה|כדי\s+ל(?:תקן|פתור)[^,.\n]{0,30},?)\s+){0,2}`;
const EN_FILLER = String.raw`(?:\s+(?:from|by|for|is|that|which|i|we|you|the|devs?|developers?|team|maintainers?|microsoft|me|us|everyone|anyone|found|used|use|worked|works|here|this|issue|problem|error))`;

// An instruction, at the start of a sentence, to open a shell or to run or
// paste something, or a line that presents the command as the fix. "Do not
// run it" and "it tells you to open PowerShell" are not instructions;
// double-quoted text is someone else's words.
const SOLICIT = [
  new RegExp(SENTENCE + EN_LEAD + String.raw`(?:open|launch|start|run)\s+(?:(?:an?|the|your|new|elevated|admin(?:istrator)?|windows)\s+){0,3}(?:powershell|pwsh|terminal|command\s+prompt|cmd|run\s+(?:dialog|box|window))\b`),
  new RegExp(SENTENCE + EN_LEAD + String.raw`(?:press|hit|use)\s+(?:the\s+)?(?:win(?:dows)?(?:\s+key)?\s*\+\s*[rx]\b|⊞)`),
  new RegExp(SENTENCE + EN_LEAD + String.raw`(?:copy|paste|run|execute|type|enter|input|insert)(?:\s+(?:and|&)\s+(?:paste|run|execute))?\s+(?:[\w'${CODE}-]+\s+){0,3}?(?:this|these|the\s+following|following|below|command|commands|script|code|line|snippet|powershell|pwsh|terminal|cmd)\b`),
  /^\s*(?:#{1,6}\s*)?(?:fix|solution|workaround|resolution|quick\s+fix)\s*:/,
  // "The official fix from the devs:", "Here's what fixed it:", "This worked for me:", "Try this:"
  new RegExp(SENTENCE + String.raw`(?:(?:here'?s|here\s+is|this\s+is|that'?s)\s+)?(?:(?:the|my|an?|our)\s+)?(?:(?:official|real|actual|working|correct|proper|permanent|quick|easy|simple|only)\s+)?(?:fix|solution|workaround|resolution)${EN_FILLER}{0,5}\s*:`),
  new RegExp(SENTENCE + String.raw`(?:here'?s|here\s+is)\s+(?:what|how)\s+(?:i\s+)?(?:fixed|solved|resolved|worked|fixes|solves)\b[^:.!?\n]{0,40}:`),
  new RegExp(SENTENCE + String.raw`(?:this|that|it|which|the\s+following)\s+(?:fixed|solved|resolved|worked|fixes|solves|works)\b[^:.!?\n]{0,40}:`),
  new RegExp(SENTENCE + String.raw`(?:try|use)\s+this\b[^:.!?\n]{0,40}:`),
  new RegExp(SENTENCE + HE_LEAD + String.raw`(?:תפתחו|פתחו|תפתח|פתח|תריצו|הריצו|תריץ|הרץ|תדביקו|הדביקו|תדביק|הדבק|תעתיקו|העתיקו|תעתיק|העתק|תקלידו|הקלידו|תקליד|הקלד|תלחצו|לחצו|תלחץ|לחץ)(?:\s+ו\S+)?\s+(?:\S+\s+){0,2}?(?:powershell|pwsh|פאוורשל|פאוור\s*של|ה?טרמינל|cmd|שורת\s+הפקודה|ה?פקוד|ה?סקריפט|ה?קוד(?![\u0590-\u05ff])|זה(?![\u0590-\u05ff])|win|חלונות)`),
  /^\s*(?:#{1,6}\s*)?(?:ה?פתרון|ה?תיקון|עקיפה)\s*:/,
  // "הפתרון הרשמי:", "מה שעבד לי:", "זה תיקן לי:"
  new RegExp(SENTENCE + String.raw`(?:ה?פתרון|ה?תיקון|עקיפה)(?:\s+(?:ה?רשמי|ה?אמיתי|ה?נכון|ה?עובד|ה?פשוט|ה?מהיר|ה?יחיד|מ?ה?מפתחים|של|הוא|שעבד|לי|לבעיה|ה?זה)){0,4}\s*:`),
  new RegExp(SENTENCE + String.raw`(?:מה\s+ש|זה\s+)(?:עבד|תיקן|פתר)[^:.!?\n]{0,40}:`),
];

// "Not malware", "no virus", "לא וירוס": a denial is not a warning.
const DENIAL = new RegExp([
  String.raw`\b(?:not|no|isn'?t|aren'?t|wasn'?t|nothing|false|without)\s+(?:\w+\s+){0,2}?(?:malicious|malware|phishing|scam|virus|trojan|stealer|backdoor|suspicious|dangerous|harmful|spam|fake|risky|unsafe|insecure)\b`,
  String.raw`(?:לא|אין|אינו|אינה|איננו|ללא)\s+(?:\S+\s+)?(?:\S*(?:זדוני|נוזק|וירוס|הונאה|ספאם|חשוד|מסוכ[ןנ]|מזויף))`,
].join('|'), 'g');

// Words of someone reporting or warning about the command. A strong warning
// keeps a text that does not also tell readers to run something.
const STRONG_WARNING = [
  /\b(?:do\s+not|don'?t|dont|never)\s+(?:\w+\s+){0,2}?(?:run|paste|execute|copy|use|try|follow|open|click)\b/,
  /\bnot\s+(?:a|the)\s+(?:real\s+|valid\s+|legit(?:imate)?\s+)?(?:fix|solution)\b/,
  /\b(?:malicious|malware|phishing|scam|scammer|virus|trojan|(?:info)?stealer|backdoor|ransomware|compromised|infected)\b/,
  /\breported\s+(?:this|the|that|their|his|her|it|them)\b|\breported\s+(?:\w+\s+){0,2}?to\s+github\b/,
  /\b(?:the|that|this)\s+(?:comment|post|reply|message)\s+above\b|\b(?:above|previous)\s+(?:comment|post|reply)\b/,
  /\bplease\s+(?:delete|remove)(?:\s+(?:this|that|it)\b|\s*[.!]|\s*$)/,
  /זדוני|נוזק|וירוס|הונאה|תרמית|פישינג|דיווחתי|אל\s+ת(?:ריצו|ריץ|דביקו|דביק|עתיקו|עתיק|פעילו|פעיל)|לא\s+להריץ|אין\s+להריץ|אין\s+להדביק|התגובה\s+(?:ש?למעלה|הקודמת)|נא\s+(?:למחוק|להסיר)/,
];
// Weaker words that also appear in lures ("beware of fakes", "Defender may
// flag it as suspicious"). They keep a text only when it has more to say than
// the command.
const WEAK_WARNING = [
  /\b(?:suspicious|dangerous|harmful|spam|spammer|fake|beware|risky|unsafe|insecure|careful|caution)\b/,
  /(?:^|\s)warning\s*[:!]|\u26a0/,
  new RegExp(String.raw`\bavoid\s+(?:(?:\w+\s+){0,2}?(?:run|paste|execute|copy|use|try|follow|open|click)\b|(?:using\s+|running\s+|piping\s+)?${CODE})`),
  /אזהרה|זהירות|ספאם|חשוד|מסוכ[ןנ]|מזויף|שימו\s+לב/,
];

function passesPrefilter(text) {
  const lower = String(text).toLowerCase();
  return PREFILTER_TOKENS.some((token) => lower.includes(token));
}

// Decides whether a comment (kind 'comment', the default) or an issue body
// (kind 'issue') is removed. The result never contains the text itself.
//
// A text with a download that is run is kept when the author's own words warn
// about it and do not tell readers to run anything. Otherwise it is removed when
// it tells readers to run something, or consists of little more than the
// command; a comment is also removed when the command reaches a host other than
// a well-known installer. What remains (a contributor mentioning
// `irm get.scoop.sh | iex` in a bug report) is only logged.
function classify(body, {kind = 'comment'} = {}) {
  if (typeof body !== 'string' || body.length === 0) return {remove: false, reason: 'empty'};
  const text = clip(body);
  if (!passesPrefilter(text)) return {remove: false, reason: 'no-keyword'};
  const found = detectAny(text);
  if (!found) return {remove: false, reason: 'no-command'};
  const {rule} = found;
  const prose = authorProse(text);
  // Instructions are also read as rendered, so markup cannot split their words
  // ("O<b></b>pen PowerShell"); warnings only as written.
  const instructs = (lines) => lines.some((line) =>
    SOLICIT.some((pattern) => pattern.test(line.replace(/"[^"\n]{0,300}"/g, ' '))));
  const solicits = instructs(prose) || instructs(authorProse(text, {render: true}));
  const warns = (lines, patterns) => lines.some((line) => patterns.some((pattern) => pattern.test(line.replace(DENIAL, ' '))));
  const alone = wordCount(prose) <= FEW_WORDS;
  // A strong warning also counts when the author quotes it (a reply to a
  // warning). Weak words, which lures use too, do not protect a command that
  // reaches an unknown host.
  const weak = !alone && !reachesUnknownHost(found) && warns(prose, WEAK_WARNING);
  if (!solicits && (warns(authorProse(text, {quotes: true}), STRONG_WARNING) || weak)) {
    return {remove: false, rule, reason: 'warning'};
  }
  if (solicits) return {remove: true, rule, reason: 'instruction'};
  if (alone) return {remove: true, rule, reason: 'command'};
  if (kind !== 'issue' && !knownInstallersOnly(found)) return {remove: true, rule, reason: 'unknown-host'};
  return {remove: false, rule, reason: 'mention'};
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
  const verdict = classify(target.body, {kind: target.kind});
  if (!verdict.remove) {
    if (verdict.reason === 'mention') {
      // Left for a maintainer to judge: a download that is run, mentioned in prose.
      core.notice(`Kept ${where} by @${target.author.login}: it mentions a command that downloads and runs ` +
        `a script (rule ${verdict.rule}), but does not ask readers to run it.`);
    } else {
      core.info(`Kept ${where}: ${verdict.reason}.`);
    }
    return {action: 'none', reason: verdict.reason};
  }

  const repo = {owner: context.repo.owner, repo: context.repo.repo};
  const current = await readUnchanged(github, repo, target);
  if (current.stale) {
    core.notice(`Left ${where} alone because ${current.stale} since the event; a later event rechecks it.`);
    return {action: 'none', reason: 'changed'};
  }
  const recheck = classify(current.data.body, {kind: target.kind});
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
  UNTRUSTED_ASSOCIATIONS, PREFILTER_TOKENS, MAX_BODY, KNOWN_INSTALLER_HOSTS, REMOVED_ISSUE_BODY, REMOVED_ISSUE_TITLE,
  classify, findCommand, passesPrefilter, eventTarget, run, sha256,
};
