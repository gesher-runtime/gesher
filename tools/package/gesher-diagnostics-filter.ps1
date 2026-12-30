# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Runs only on collected copies. Never falls back to copying an unfiltered file.
# The original collection reports are never copied. Only these fixed facts
# from them are rebuilt: whether collection completed, the protected
# collector's numeric exit code and whether it produced its report.
function Write-FilteredDiagnostics([string] $Source, [string] $Destination, [bool] $CollectionComplete,
    [Nullable[int]] $ProtectedExitCode = $null,
    [ValidateSet('not-run', 'present', 'missing', IgnoreCase = $false)][string] $ProtectedReport = 'not-run') {
    if (-not ('GesherDiagnosticsFilter' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Text;
using System.Text.RegularExpressions;
public static class GesherDiagnosticsFilter {
    // Timeouts and bounded lines apply to untrusted application log text.
    static Regex Pattern(string value, bool compiled = true) {
        return new Regex(value, RegexOptions.IgnoreCase | RegexOptions.CultureInvariant | RegexOptions.Singleline |
                         (compiled ? RegexOptions.Compiled : RegexOptions.None),
                         TimeSpan.FromSeconds(1));
    }
    // Field and header names whose value is a credential or personal detail,
    // matched backwards from the end of a whole name so that each name is
    // read once. A name in the first group may carry any prefix
    // (X-Goog-Api-Key, aws_secret_access_key, ASP.NET_SessionId); the
    // others are whole names.
    const string KeyNames = @"(?<=token|secret|password|passwd|passphrase|passcode|[._\-]pwd|cookie2?|authorization|auth|credential|sessionid|session_id|apikey|api_key|api-key|(?<![\w.\-])x-[\w.\-]*-key|(?:private|secret|access|account|signing|encryption|session|master|client|app|subscription|license)[_-]?key(?:[_-]?id)?|access[_-]?signature|jwt|email|phone|ssid|bssid|username|user_name|user|account|android[_ -]?id|reg[_ -]?ids?|registration[_ -]?ids?|imei|imsi|serial|device[_ -]?id|computername|hostname|name|address|latitude|longitude" +
        @"|(?<![\w.\-])(?:pwd|--key|--pass|x-goog-spatula|x-goog-iap-jwt-assertion|(?:www|proxy)-authenticate|x-firebase-appcheck|x-hub-signature(?:-256)?|estsauth(?:persistent)?|cf_clearance|__cf_bm|__(?:secure|host)-[\w.\-]*)" +
        // Credential query parameters (OAuth codes, signed-URL signatures,
        // API keys) outside a URL whose scheme already drops the tail.
        @"|[?&#](?:code|sig|signature|key|x-amz-signature|x-goog-signature)" +
        // Plural names, and session cookies named after their framework
        // (laravel_session, auth_session).
        @"|" + Plurals + @"|[._\-]session" +
        // Upper-case session cookies; case keeps "Session" prose out.
        @"|" + UpperSessions +
        // Session cookies (SID, HSID, APISID, LSID, SIDCC, PHPSESSID,
        // connect.sid; __Secure-1PSID above). Case keeps resId/themeResId-
        // style names out.
        @"|" + Sids + ")";
    const string Plurals = @"tokens|secrets|passwords|cookies|credentials|(?<![\w.\-])keys" +
        @"|(?:api|private|secret|access|account|signing|encryption|session|master|client|app|subscription|license)[_-]?keys";
    const string UpperSessions = @"(?<![\w.\-])(?-i:NID|SESSION|ASPSESSIONID[A-Z]{8})";
    const string Sids = @"(?<![\w.\-])sid|[._\-]sid|(?<![\w.\-])(?-i:[A-Z0-9]*SID(?:CC|TS)?)";
    // A named field that holds no credential, read from the end of its name.
    // These checks run only for the few names that match KeyNames, in a
    // separate expression so that the scan for names stays simple.
    // One whitespace run before the separator and one after it, so that a
    // long run of spaces is read once.
    const string Separator = @"(?:\(\))?[""']?\s*(?:[:=]\s*)?";
    const string ValueEnd = @"(?:[\s,;&)}\]]|$)";
    static readonly Regex Unlabeled = Pattern(@"\G(?:" +
        // A value that only says a credential is absent or present.
        Separator + @"(?:""(?:true|false|null|none|nil|undefined|empty)""|'(?:true|false|null|none|nil|undefined|empty)'|true|false|null|none|nil|undefined|empty|\(none\)|\(null\)|""""|'')" + ValueEnd +
        // A count after a plural name (tokens=5, max_tokens=4096, cookies: 4)
        // or a numeric status code (?code=403).
        @"|(?<=" + Plurals + @"|[._\-]session|[?&#]code)" + Separator + @"[""']?[+-]?\d+(?:\.\d+)?[""']?" + ValueEnd +
        // A bare plural ending its line ("Loaded tokens:") introduces no value.
        @"|(?<=(?<![\w.\-])(?:" + Plurals + @"))(?:\(\))?[""']?\s*[:=]\s*$" +
        // Upper-case session names count only as cookie assignments, so that
        // "SESSION: started" and "NID: 42" stay.
        @"|(?<=" + UpperSessions + @")(?!(?:\(\))?[""']?\s*=)" +
        // A Windows SID value is left to the SID rule.
        @"|(?<=" + Sids + @")(?:\(\))?[""']?\s*[:=]\s*[""']?S-1-\d)");
    // A bare plural ending its record introduces a list whose items may follow
    // on indented records (YAML "secrets:", INI "passwords =").
    static readonly Regex BarePlural = Pattern(@"(?<![\w.\-])(?:" + Plurals + @")(?:\(\))?[""']?\s*[:=]\s*$");
    const string Name = @"(?>[\w.\-]+)";
    // Names of personal details. Their values are removed like credentials,
    // but only an indented record may continue one: a "- " list item after
    // "package name:" is ordinary text.
    static readonly Regex PersonalName = Pattern(@"(?:email|phone|ssid|username|user_name|user|account|android[_ -]?id|reg[_ -]?ids?|registration[_ -]?ids?|imei|imsi|serial|device[_ -]?id|computername|hostname|name|address|latitude|longitude)$");
    // XML element and entry names, read from the end of a whole name. A
    // credential value may continue on the next records when its element
    // stays open; cookie and session elements may only hold others.
    const string XmlValueNames = @"password|passwd|passphrase|(?<![\w.\-])pass|token|tokens|secret|apikey|api_key|api-key|credential|credentials|sessionid|session_id";
    const string XmlNames = XmlValueNames + @"|cookie|cookies|session";
    // A '<' right after a name is a generic type or a compiler-generated
    // member (Optional<AccessToken>, TokenService.<RefreshToken>d__5), and
    // so is an element followed by a compiler suffix (<GetToken>d__5).
    const string XmlStart = @"(?<![\w.$`])<";
    const string XmlTagEnd = @"(?<!/)>(?![a-z]__)";
    // A credential element whose start tag does not close on its record, and
    // a credential entry whose start tag or text does not close on its record
    // (<setting name="Password"> before its <value>, an Android preference
    // holding a newline).
    const string XmlElement = XmlStart + @"(?>[\w.\-:]+)(?<=" + XmlValueNames + @")(?>[^<>]*)";
    static readonly Regex XmlOpen = Pattern(XmlElement + @"$" +
        @"|<(?>[\w.\-:]+)(?>[^<>]*?\s(?:[\w.\-]+:)?(?:key|name)\s*=\s*[""'](?>[^""'<>]*)(?<=" + XmlValueNames + @")[""'])(?>[^<>]*)(?:$|(?<!/)>(?>[^<]*)$)");
    // A credential element left open at the end of a record that holds only
    // tags (<Password> alone, <Token>first): its text or child elements
    // follow, so the next record must close it.
    static readonly Regex XmlOpenRecord = Pattern(@"^\s*(?:<[^<>]*>\s*)*" + XmlElement + XmlTagEnd + @"(?>[^<]*)$");
    // In other text, a credential element open at the end of a record is a
    // placeholder or a message ("--token <token>", "unexpected element
    // <Password>"). Its value continued only if a later record closes it.
    static readonly Regex XmlOpenText = Pattern(XmlElement + XmlTagEnd + @"(?>[^<]*)$");
    static readonly Regex XmlStartTag = Pattern(XmlStart + @"(?>[\w.\-:]+)(?<=" + XmlValueNames + @")(?![\w.\-:])");
    static readonly Regex XmlEndTag = Pattern(@"</(?>[\w.\-:]+)(?<=" + XmlValueNames + @")\s*>");
    // A field value that is only a placeholder ("--token <token>",
    // "Authorization: Bearer <token>") holds nothing to continue.
    static readonly Regex Placeholder = Pattern(@"^(?:(?:Bearer|Basic|Digest|Token)\s+)?<[\w.\- ]+>$");
    const string FieldNames = @"(?<![\w.\-])(?:" + Name + @"(?=(?:\(\))?[""']?\s*[:=])" + KeyNames + @"(?<end>)(?:\(\))?[""']?\s*[:=]\s*" +
                              // Short names count only as JSON members ({"pin": x, "pass": x}).
                              @"|(?<=(?:^|[{,])\s*"")(?:pass|pin)(?="")(?<end>)""\s*:\s*" +
                              @"|--" + Name + @"(?=(?:\(\))?[""']?\s)" + KeyNames + @"(?<end>)(?:\(\))?[""']?\s+" +
                              // PowerShell and other single-dash credential parameters
                              // (-Password x, -Token x, -ApiKey x, openssl -passin x).
                              @"|-\w*(?:password|passwd|passphrase|token|secret|apikey|credential)\s+|-pass(?:in|out)?\s+";
    static readonly Regex Fields = Pattern(FieldNames + ")");
    // user:password after curl -u/-U (--user and --proxy-user above), only on
    // curl command lines, including the records a curl command continues on
    // after a trailing \, ` or ^: elsewhere -u is a user ID (docker run -u
    // 1000:1000) or starts another option (-update:check).
    static readonly Regex CurlCommand = Pattern(@"\bcurl\b");
    static readonly Regex ContinuedCommand = Pattern(@"[\\`^]\s*$");
    static Regex curlFields;
    static Regex CurlFields {
        get {
            if (curlFields == null)
                curlFields = Pattern(FieldNames + @"|-u\s*(?=""[^""\r\n]*:[^""\r\n]|'[^'\r\n]*:[^'\r\n]|[^\s""':]+:\S))");
            return curlFields;
        }
    }
    static Match NextField(Match field, string line) {
        while (field.Success && field.Groups["end"].Success && Unlabeled.IsMatch(line, field.Groups["end"].Index))
            field = field.NextMatch();
        return field;
    }
    // A private key block may span records; every record up to its end
    // marker is removed.
    static readonly Regex PrivateKeyBegin = Pattern(@"-----BEGIN [A-Z0-9 ]*PRIVATE KEY[A-Z ]*-----");
    static readonly Regex PrivateKeyEnd = Pattern(@"-----END [A-Z0-9 ]*PRIVATE KEY[A-Z ]*-----");
    static readonly Regex XmlAttribute = Pattern(@"\G\s+[\w.\-:]+\s*=\s*[""']");
    static readonly Regex BareScheme = Pattern(@"\b(?:Bearer|Basic|account64)\s*$");
    static readonly Regex[] Rules = new Regex[] {
        // Well-known credential formats, whatever field or text carries them:
        // JWT/JWS/JWE and other encoded JSON, Google OAuth access, refresh,
        // master and authorization-code tokens, Google API keys and OAuth
        // client secrets, GitHub, GitLab, Slack, Stripe, sk- style API keys,
        // Hugging Face, npm and SendGrid tokens, AWS access key IDs and
        // Microsoft account tokens.
        Pattern(@"(?-i:\beyJ[A-Za-z0-9_-]{8,}(?:\.[A-Za-z0-9_-]*)*)|\b(?:ya29\.|aas_et/|oauth2_4/|oauth2rt_|1//)[^\s<>""']+|\b4/0[A-Za-z0-9_-]{20,}" +
                @"|(?-i:\b(?:AIza[0-9A-Za-z_-]{35}|GOCSPX-[0-9A-Za-z_-]{10,}|gh[pousr]_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|glpat-[A-Za-z0-9_-]{20,}" +
                @"|xox[abeoprs]-[A-Za-z0-9_-]{8,}|xapp-[A-Za-z0-9_-]{8,}|(?:sk|rk)_(?:live|test)_[A-Za-z0-9]{10,}|whsec_[A-Za-z0-9]{20,}|sk-(?:proj-|ant-)?[A-Za-z0-9_-]{20,}" +
                @"|hf_[A-Za-z0-9]{30,}|npm_[A-Za-z0-9]{30,}|SG\.[A-Za-z0-9_-]{16,}\.[A-Za-z0-9_-]{16,}|(?:AKIA|ASIA|AGPA|AIDA|AROA|ANPA|ANVA|AIPA)[A-Z0-9]{16}\b" +
                @"|Ew[A-D][A-Za-z0-9+/_-]{40,}={0,2}|M\.[CR]\d+_[A-Z0-9]+\.[A-Za-z0-9!*$_.-]{20,}))"),
        // Cookie lists without a field separator ("cookie a=1; b=2",
        // "cookies [sid=...]"): the word is followed directly by a cookie
        // whose value ends in ';' or is long. "cookie policy=strict" and
        // "cookies synced count=12" stay.
        Pattern(@"\b(?:set-)?cookies?2?\b[\s:""'\[(]*[^\s=;,""'()\[\]]+=(?:[^\s;]*;|[^\s;]{16,}).*"),
        // A PowerShell secure string built from plain text.
        Pattern(@"\bConvertTo-SecureString\b.*"),
        // XML credential elements and entries, with their text up to the
        // next tag: <Password>x</Password>, <entry key="password">x</entry>,
        // Android preferences <string name="auth_token">x</string> and
        // <add key="ApiKey" value="x"/>.
        Pattern(XmlStart + @"(?>[\w.\-:]+)(?<=" + XmlNames + @")(?>\s[^<>]*)?>(?![a-z]__)[^<]*" +
                @"|<(?>[\w.\-:]+)[^<>]*?\s(?:[\w.\-]+:)?(?:key|name)\s*=\s*[""'](?>[^""'<>]*)(?<=" + XmlNames + @")[""'](?>[^<>]*)>?[^<]*"),
        // Credentials in the user part of a scheme-less URL.
        Pattern(@"//[^\s/?#@:]+:[^\s/?#@]*@[^\s/?#]*"),
        Pattern(@"\b(?:Bearer|Basic)\s+.*|\baccount64\s+.*"),
        Pattern(@"\b(?:[A-Z][A-Z0-9+.-]*://|mailto:|tel:).*"),
        // A path may contain spaces and unquoted personal document names.
        // Keep the diagnostic before it; discard the entire path-bearing tail.
        Pattern(@"(?:\b[A-Z]:[\\/]|\\\\|\\(?:Device\\|Users\\|\?\?\\)|(?<![\p{L}\p{N}_.-])[\p{L}\p{N}_.-]+\\|(?<![\w/])/(?![/*])).*"),
        Pattern(@"(?<![\p{L}\p{N}._%+\-])[\p{L}\p{N}._%+\-]+@[\p{L}\p{N}.\-]+"),
        Pattern(@"S-1-(?:5-21|12-1)(?:-\d+)+"),
        Pattern(@"(?<!\w)(?:\d{1,3}\.){3}\d{1,3}(?!\w)"),
        Pattern(@"(?<![\w:])[0-9a-f:]*::[0-9a-f:]*(?:%\w+)?(?![\w:])"),
        Pattern(@"\b(?:[0-9a-f]{1,4}:){3,7}[0-9a-f]{1,4}(?:%\w+)?\b"),
        Pattern(@"\b(?:[0-9a-f]{2}[-:]){5}[0-9a-f]{2}\b"),
        Pattern(@"\b[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}\b"),
        Pattern(@"\b[0-9a-f]{32,}\b"),
        Pattern(@"(?<![\p{L}\p{N}_])\+?\d(?:[ \t().+\-]*\d){6,}(?![\p{L}\p{N}_])")
    };
    // An FCM registration token with the instance ID before it. Applied
    // before the encoded-run rule, which would otherwise remove only the
    // long token and keep the shorter instance ID.
    static readonly Regex FcmToken = Pattern(@"(?-i:(?<![A-Za-z0-9_-])(?:[A-Za-z0-9_-]+:)?APA91b[A-Za-z0-9_-]+)");
    static readonly Regex UnicodeEscape = Pattern(@"\\u([0-9a-f]{4})");
    // Base64/base64url text can carry credentials that the plain-text rules
    // cannot see (for example an OAuth token and a registration ID inside a
    // logged protobuf request). Any run of at least LongEncoded characters of
    // the combined alphabet is removed outright: stack frames, dotted names
    // and messages do not form such runs, and long hex digests are already
    // removed below. Shorter runs stay unless their decoded bytes contain a
    // known credential prefix. A record ending
    // in a run of exactly a standard wrap width (PEM wraps at 64, MIME and
    // Android Base64.DEFAULT at 76) may continue on the next record, so the
    // trailing run of that record is removed as well, however short.
    const int LongEncoded = 64;
    // '=' may also separate a key from its value, so it bounds a run only as
    // trailing padding.
    const string EncodedRun = @"(?<![A-Z0-9+/_-])[A-Z0-9+/_-]{16,}={0,2}(?![A-Z0-9+/_-])";
    static readonly Regex Encoded = Pattern(EncodedRun);
    static readonly Regex EncodedEnd = Pattern(@"(?<![A-Z0-9+/_-])[A-Z0-9+/_-]{64,76}\s*$");
    static readonly Regex EncodedTail = Pattern(@"(?<=^|[\s:=,(\[])(?:[A-Z0-9+/_-]+={0,2}|={1,2})\s*$");
    static readonly string[] EncodedSecrets = new string[] {
        "ya29.", "1//", "eyJ", "aas_et/", "oauth2_4/", "oauth2rt_", "APA91b", "Bearer ", "Basic ", "PRIVATE KEY",
        "-----BEGIN", "AIza", "GOCSPX-", "ghp_", "gho_", "ghu_", "ghs_", "ghr_", "github_pat_", "glpat-", "xox",
        "AKIA", "ASIA", "sk_live_", "rk_live_", "sk_test_", "rk_test_", "sk-", "hf_", "npm_", "SG.", "xapp-", "whsec_",
        "EwA", "EwB", "EwC", "EwD", "M.C", "M.R", "4/0", "SID=", "token", "Token", "secret", "Secret",
        "password", "Password", "Cookie", "cookie", "Authorization"
    };
    static bool DecodesToSecret(string run) {
        // Decode both alphabets without exceptions or runtime differences in
        // unused trailing bits; each char holds one decoded byte.
        var decoded = new StringBuilder(run.Length);
        int buffer = 0, bits = 0;
        foreach (char c in run) {
            int value;
            if (c >= 'A' && c <= 'Z') value = c - 'A';
            else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
            else if (c >= '0' && c <= '9') value = c - '0' + 52;
            else if (c == '+' || c == '-') value = 62;
            else if (c == '/' || c == '_') value = 63;
            else if (c == '=') break;
            else return true;
            buffer = (buffer << 6) | value;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                decoded.Append((char)((buffer >> bits) & 0xff));
                buffer &= (1 << bits) - 1;
            }
        }
        string text = decoded.ToString();
        foreach (string secret in EncodedSecrets)
            if (text.IndexOf(secret, StringComparison.Ordinal) >= 0) return true;
        return false;
    }
    static bool HasAlphanumeric(string run) {
        foreach (char c in run) if (Char.IsLetterOrDigit(c)) return true;
        return false;
    }
    static string RedactEncoded(string line) {
        return Encoded.Replace(line, delegate(Match m) {
            string run = m.Value.TrimEnd('=');
            if (!HasAlphanumeric(run)) return m.Value;
            return run.Length >= LongEncoded || DecodesToSecret(m.Value) ? "<filtered>" : m.Value;
        });
    }
    static bool EndsWrappedEncoding(string line) {
        Match end = EncodedEnd.Match(line);
        if (!end.Success) return false;
        int length = end.Value.Trim().Length;
        return (length == 64 || length == 76) && HasAlphanumeric(end.Value);
    }
    static Regex[] IdentityRules(string[] identities) {
        var rules = new System.Collections.Generic.List<Regex>();
        foreach (string identity in identities) {
            if (!String.IsNullOrWhiteSpace(identity))
                rules.Add(Pattern(@"(?<![\p{L}\p{N}_])" + Regex.Escape(identity) + @"(?![\p{L}\p{N}_])", false));
        }
        return rules.ToArray();
    }
    // What a record leaves open for the records after it.
    sealed class Continuation {
        public bool Encoded;
        public bool PrivateKey;
        // A curl command continues on this record.
        public bool Curl;
        // A credential element of an XML record is open: this record must
        // close it.
        public bool XmlClose;
        // A credential element was left open in other text: a later record
        // that closes one without opening it continues its value.
        public bool XmlWatch;
        // Output positions: where the record being read starts, where the
        // records that left an element open start (the first one, for
        // XmlWatch), and where the first record starts that an unclear value
        // in the record being read may reach back to.
        public long Start, XmlCloseFrom, XmlWatchFrom, From;
    }
    // The line that replaces the rest of a file from an unclear value on.
    public const string CutMarker = "[rest of file removed by the diagnostics filter]";
    // A credential or personal value whose end cannot be told. From is the
    // output position of the first record that may hold part of it: the
    // record being read, or an earlier record that left a credential element
    // open, which this value may continue.
    sealed class UnclearValue : Exception {
        public readonly long From;
        public UnclearValue(long from) : base("Unclear sensitive value") { From = from; }
    }
    static UnclearValue Unclear(Continuation open) {
        return new UnclearValue(open.From);
    }
    // Whether a decoded record ends a credential element without starting it.
    static bool EndsElement(string line) {
        Match end = XmlEndTag.Match(line);
        if (!end.Success) return false;
        Match start = XmlStartTag.Match(line);
        return !start.Success || start.Index > end.Index;
    }
    // Which next records may continue the last credential value of a record.
    const int NotContinued = 0, IndentedContinues = 1, ListContinues = 2;
    public static string Redact(string line, string[] identities) {
        int continues;
        return RedactLine(line, IdentityRules(identities), out continues, new Continuation());
    }
    static string Normalize(string line, out bool escapedQuotes) {
        escapedQuotes = false;
        // Decode common log encodings before matching so encoded paths, JSON
        // fields and email addresses do not bypass the same rules.
        for (int i = 0; i < 2; ++i) {
            line = Uri.UnescapeDataString(line);
            line = UnicodeEscape.Replace(line, delegate(Match m) {
                return ((char)Convert.ToInt32(m.Groups[1].Value, 16)).ToString();
            });
            // Escaped quotes make a physical value boundary ambiguous, even
            // when the apparent closing quote is at the end of this line.
            escapedQuotes |= line.Contains("\\\"") || line.Contains("\\'");
            line = line.Replace("\\\"", "\"").Replace("\\/", "/");
        }
        return line;
    }
    // Removes private key blocks: from a begin marker to its end marker,
    // across records. The text after an end marker stays for the other rules.
    static string RedactPrivateKeys(string line, Continuation open) {
        var kept = new StringBuilder();
        int start = 0;
        while (true) {
            if (open.PrivateKey) {
                Match end = PrivateKeyEnd.Match(line, start);
                if (!end.Success) return kept.Append("<filtered>").ToString();
                kept.Append("<filtered>");
                start = end.Index + end.Length;
                open.PrivateKey = false;
            }
            Match begin = PrivateKeyBegin.Match(line, start);
            if (!begin.Success) return kept.Append(line, start, line.Length - start).ToString();
            kept.Append(line, start, begin.Index - start);
            start = begin.Index;
            open.PrivateKey = true;
        }
    }
    static string RedactLine(string line, Regex[] identities, out int continues, Continuation open) {
        bool escapedQuotes;
        line = Normalize(line, out escapedQuotes);
        // An XML record left a credential element open: this record must
        // close it, and that end tag is accounted for.
        bool closes = open.XmlClose;
        open.XmlClose = false;
        if (closes && !line.TrimStart().StartsWith("</", StringComparison.Ordinal))
            throw Unclear(open);
        // The records after the first such element, up to this one, were
        // its value.
        if (open.XmlWatch && !closes && EndsElement(line))
            throw new UnclearValue(Math.Min(open.From, open.XmlWatchFrom));
        // When a key block stays open, the rest of this record and the next
        // records, whatever their indentation, belong to it.
        line = RedactPrivateKeys(line, open);
        // A wrapped encoded block continues on this record: its trailing run
        // is part of the same value, however short. Decide whether the block
        // continues on the next record before any rule changes this one.
        bool continuation = open.Encoded;
        open.Encoded = !open.PrivateKey && EndsWrappedEncoding(line);
        if (continuation) line = EncodedTail.Replace(line, "<filtered>", 1);
        if (BareScheme.IsMatch(line))
            throw Unclear(open);
        // The value of an open credential element or entry may continue on the
        // next records, indented or not.
        if (XmlOpen.IsMatch(line))
            throw Unclear(open);
        if (XmlOpenRecord.IsMatch(line)) {
            open.XmlClose = true;
            open.XmlCloseFrom = open.Start;
        } else if (XmlOpenText.IsMatch(line)) {
            if (!open.XmlWatch) open.XmlWatchFrom = open.Start;
            open.XmlWatch = true;
        }
        // A command continued after a trailing \, ` or ^ stays a curl
        // command on the next record.
        bool curl = open.Curl || CurlCommand.IsMatch(line);
        open.Curl = curl && ContinuedCommand.IsMatch(line);
        Match firstField = NextField((curl ? CurlFields : Fields).Match(line), line);
        bool labeled = firstField.Success && !open.PrivateKey;
        if (labeled && escapedQuotes)
            throw Unclear(open);
        // Whether the last credential value of this record may continue on
        // the next record.
        continues = NotContinued;
        for (Match sensitive = firstField; labeled && sensitive.Success; sensitive = NextField(sensitive.NextMatch(), line)) {
            string value = line.Substring(sensitive.Index + sensitive.Length).Trim();
            // A physical continuation could otherwise be exported as a new,
            // unlabeled line. Cut the file when the boundary is ambiguous.
            if (value.Length == 0 || value.EndsWith("\\") || (curl && (value.EndsWith("`") || value.EndsWith("^"))) ||
                ((value[0] == '\"' || value[0] == '\'') && value.IndexOf(value[0], 1) < 0) ||
                (value[0] == '[' && value.IndexOf(']') < 0) ||
                (value[0] == '{' && value.IndexOf('}') < 0))
                throw Unclear(open);
            if (value[0] == '\"' || value[0] == '\'') {
                int closing = value.IndexOf(value[0], 1);
                string tail = value.Substring(closing + 1).TrimStart();
                // JSON, an XML attribute before the end of its tag or
                // before another quoted attribute, or a command-line
                // argument (--password "x" next, -u "user:x" next).
                string label = sensitive.Value.TrimEnd();
                bool argument = label[label.Length - 1] != ':' && label[label.Length - 1] != '=';
                if (tail.Length != 0 && tail[0] != ',' && tail[0] != '}' && tail[0] != ']' && tail[0] != '>' &&
                    !tail.StartsWith("/>", StringComparison.Ordinal) && !XmlAttribute.IsMatch(value, closing + 1) &&
                    !(argument && Char.IsWhiteSpace(value[closing + 1])))
                    throw Unclear(open);
                // A quoted value whose JSON member or XML element closes on
                // this record cannot continue on the next one, so indented
                // JSON and Android preferences files stay.
                tail = tail.TrimEnd();
                bool closed = tail.Length == 0 || tail[0] == ',' || tail[0] == '}' || tail[0] == ']' ||
                              tail.EndsWith("/>", StringComparison.Ordinal) || (tail[0] == '>' && tail.IndexOf("</", StringComparison.Ordinal) >= 0);
                continues = closed ? NotContinued : Continues(sensitive, line);
            } else {
                continues = Placeholder.IsMatch(value) ? NotContinued : Continues(sensitive, line);
            }
        }
        // A bare plural ending the record ("secrets:", "passwords =")
        // introduces values that may follow on the next records.
        if (BarePlural.IsMatch(line)) continues = ListContinues;
        if (firstField.Success) line = line.Substring(0, firstField.Index) + "<filtered>";
        return RedactText(line, identities);
    }
    // A personal detail may continue only on an indented record; a
    // credential also on a "- " list item.
    static int Continues(Match field, string line) {
        Group end = field.Groups["end"];
        if (end.Success && !field.Value.StartsWith("--", StringComparison.Ordinal) &&
            PersonalName.IsMatch(line.Substring(field.Index, end.Index - field.Index)))
            return IndentedContinues;
        return ListContinues;
    }
    static string RedactText(string line, Regex[] identities) {
        // Before other rules split a run into fragments shorter than the limit.
        if (line.IndexOf("APA91b", StringComparison.Ordinal) >= 0) line = FcmToken.Replace(line, "<filtered>");
        line = RedactEncoded(line);
        foreach (Regex rule in Rules) line = rule.Replace(line, "<filtered>");
        // Match structural keys/addresses first. A local username such as
        // 'user' must not hide a field name or break email matching.
        foreach (Regex identity in identities) line = identity.Replace(line, "<identity>");
        return line;
    }
    static readonly Regex Timestamp = new Regex(@"^(?:\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}|\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})?)");
    // A logcat header after the timestamp: threadtime ("1234  5678 E Auth    : ",
    // with the process and thread IDs possibly filtered already) and brief
    // ("W/Auth: ", "E/Auth( 1234): "). Its tag is a name chosen by the code that
    // logs, not a field: "Auth" names the component, and the header is kept
    // apart from the message, whose fields are still removed.
    static readonly Regex LogcatHeader = new Regex(@"^(?:\s*(?:\d+|<filtered>)\s+(?:\d+\s+)?[VDIWEF]\s+|\s*[VDIWEF]/)(?<tag>[\w.$/\[\]-]+)(?:\(\s*\d+\))?\s*:\s",
                                                       RegexOptions.CultureInvariant);
    // A tag named after a credential value (Token, Password, Cookie) is read
    // as a field, as before: its message may be that value.
    static readonly Regex AuthTag = Pattern(@"auth$");
    static string RedactRecord(string line, Regex[] identities, out int continues, Continuation open) {
        Match stamp = Timestamp.Match(line);
        string rest = line.Substring(stamp.Length);
        Match header = LogcatHeader.Match(rest);
        if (header.Success) {
            Group tag = header.Groups["tag"];
            string named = header.Value.Substring(tag.Index);
            // A tag that another rule would change (a local name, "tel:") is
            // read with its message, as before.
            if ((AuthTag.IsMatch(tag.Value) || !Fields.IsMatch(tag.Value + ": x")) && RedactText(named, identities) == named) {
                return stamp.Value + RedactText(header.Value.Substring(0, tag.Index), identities) + named +
                       RedactLine(rest.Substring(header.Length), identities, out continues, open);
            }
            // The message after a credential tag is removed with the tag,
            // also after a brief process ID ("I/Password( 12): x").
            RedactLine(rest, identities, out continues, open);
            return stamp.Value + RedactText(rest.Substring(0, tag.Index) + "<filtered>", identities);
        }
        return stamp.Value + RedactLine(rest, identities, out continues, open);
    }
    // An indented record or an empty one may continue the value of the record
    // before it, and a credential value also a YAML sequence item ("- x").
    static bool Continues(string text, int continues) {
        if (continues == NotContinued) return false;
        return text.Length == 0 || Char.IsWhiteSpace(text[0]) ||
               (continues == ListContinues && text[0] == '-' && (text.Length == 1 || Char.IsWhiteSpace(text[1])));
    }
    // Writes records as StreamWriter.WriteLine does, counting the bytes
    // written, so that the file can be cut back to where a record starts.
    sealed class Output {
        readonly Stream stream;
        readonly Encoding encoding = new UTF8Encoding(false);
        public long Length;
        public Output(Stream stream) {
            this.stream = stream;
        }
        public void WriteLine(string text) {
            byte[] bytes = encoding.GetBytes(text + Environment.NewLine);
            stream.Write(bytes, 0, bytes.Length);
            Length += bytes.Length;
        }
        public void CutAt(long position) {
            stream.SetLength(position);
            stream.Position = position;
            Length = position;
        }
    }
    // Filters one record. At a value whose end cannot be told, replaces the
    // rest of the file, from the first record that may hold part of the
    // value, with CutMarker, and returns where the cut starts; otherwise
    // returns -1.
    static long Record(string text, Regex[] identities, ref int sensitivePreviousLine, Continuation open, Output output) {
        open.Start = output.Length;
        // The previous XML record may have left open the element whose value
        // this record holds.
        open.From = open.XmlClose ? Math.Min(open.Start, open.XmlCloseFrom) : open.Start;
        try {
            if (Continues(text, sensitivePreviousLine)) throw Unclear(open);
            output.WriteLine(RedactRecord(text, identities, out sensitivePreviousLine, open));
            return -1;
        } catch (UnclearValue unclear) {
            output.CutAt(unclear.From);
            output.WriteLine(CutMarker);
            return unclear.From;
        }
    }
    // Returns whether the file was cut. Text that cannot be read as log text
    // (not UTF-8, a control character, a line of 64 Ki characters or more)
    // and a rule timeout still throw, also after a cut, so that the whole
    // file is omitted.
    public static bool File(string source, string destination, string[] identities) {
        using (var input = new StreamReader(source, new UTF8Encoding(false, true), false))
        using (var stream = new FileStream(destination, FileMode.Create, FileAccess.Write, FileShare.None, 65536)) {
            var output = new Output(stream);
            var line = new StringBuilder();
            Regex[] identityRules = IdentityRules(identities);
            int sensitivePreviousLine = NotContinued;
            var open = new Continuation();
            long cut = -1, watch = -1;
            int c;
            while (true) {
                c = input.Read();
                if (c == '\n' || (c == -1 && line.Length != 0)) {
                    string text = line.ToString();
                    line.Length = 0;
                    if (cut < 0) {
                        cut = Record(text, identityRules, ref sensitivePreviousLine, open, output);
                        // An element left open in other text before the cut
                        // holds the records after it as its value if the cut
                        // record or a later one ends it, as when no cut is made.
                        if (cut >= 0 && open.XmlWatch && open.XmlWatchFrom < cut) watch = open.XmlWatchFrom;
                    }
                    if (watch >= 0) {
                        bool escapedQuotes;
                        if (EndsElement(Normalize(text, out escapedQuotes))) {
                            output.CutAt(watch);
                            output.WriteLine(CutMarker);
                            watch = -1;
                        }
                    }
                } else if (c != -1) {
                    if ((c < 32 && c != '\r' && c != '\t') || c == 127 || line.Length >= 65536)
                        throw new InvalidDataException("Unsupported log text");
                    line.Append((char)c);
                }
                if (c == -1) return cut >= 0;
            }
        }
    }
}
'@
    }
    [void][IO.Directory]::CreateDirectory($Destination)
    $identities = [string[]]@($env:USERNAME, $env:COMPUTERNAME, $env:USERDOMAIN,
        [Environment]::UserName, [Environment]::MachineName)
    $count = 0
    $omitted = 0
    $failed = 0
    $cut = 0
    foreach ($file in Get-ChildItem -LiteralPath $Source -Recurse -File -Force | Sort-Object FullName) {
        # Rebuild collection reports: they can contain arbitrary filenames and
        # exception messages. Raw logcat and unknown/binary formats stay local.
        if ($file.Name -in @('collection.txt', 'collection.tsv', 'root-security.txt') -or
            $file.Name -notmatch '\.(log|txt|tsv)(\.\d+)?$') { $omitted++; continue }
        $count++
        # No source filename or directory becomes a ZIP entry name.
        $target = Join-Path $Destination ('log-{0:D4}.txt' -f $count)
        # A file cut at an unclear value keeps its lines before that value.
        try { if ([GesherDiagnosticsFilter]::File($file.FullName, $target, $identities)) { $cut++ } }
        catch {
            if ([IO.File]::Exists($target)) { Remove-Item -LiteralPath $target -Force -ErrorAction Stop }
            $failed++
        }
    }
    $summary = @(
        'Filtered diagnostics. Review before sharing: free-form application text may contain personal information.',
        'Cookies, tokens, passwords and other credentials of any service, long encoded data, local identities, paths, URLs, contacts and device/network identifiers are filtered.',
        'Original filenames, raw logcat, unknown formats and original collection reports are omitted.',
        'Full diagnostics remain available separately for private troubleshooting.',
        "Collected UTC: $([DateTime]::UtcNow.ToString('o'))",
        "Collection complete: $CollectionComplete")
    if ($ProtectedReport -eq 'not-run') {
        $summary += 'Protected collection: not run'
    } else {
        # An integer and one of two fixed words; nothing else from the
        # protected collector's output is carried over.
        if ($null -ne $ProtectedExitCode) {
            $summary += 'Protected collection exit code: ' + ([int]$ProtectedExitCode).ToString([Globalization.CultureInfo]::InvariantCulture)
        }
        $summary += "Protected report: $ProtectedReport"
    }
    $summary += @("Text files included: $($count - $failed)", "Files omitted by format/report policy: $omitted",
        "Files omitted after filtering failure: $failed", "Files cut short at an unclear value: $cut")
    [IO.File]::WriteAllLines((Join-Path $Destination 'collection.txt'), [string[]]$summary, [Text.UTF8Encoding]::new($false))
    # A cut file is partial too.
    return $failed -eq 0 -and $cut -eq 0
}
