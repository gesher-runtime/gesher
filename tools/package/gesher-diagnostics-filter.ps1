# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Runs only on collected copies. Never falls back to copying an unfiltered file.
function Write-FilteredDiagnostics([string] $Source, [string] $Destination, [bool] $CollectionComplete) {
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
    const string Plurals = @"tokens|secrets|passwords|cookies|credentials";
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
    // XML element and entry names, read from the end of a whole name. A
    // credential value may continue on the next records when its element
    // stays open; cookie and session elements may only hold others.
    const string XmlValueNames = @"password|passwd|passphrase|(?<![\w.\-])pass|token|tokens|secret|apikey|api_key|api-key|credential|credentials|sessionid|session_id";
    const string XmlNames = XmlValueNames + @"|cookie|cookies|session";
    // A '<' right after a name is a generic type or a compiler-generated
    // member (Optional<AccessToken>, TokenService.<RefreshToken>d__5).
    const string XmlStart = @"(?<![\w.$`])<";
    // A credential element whose start tag does not close on its record or
    // whose text starts on the next record, and a credential entry whose text
    // does not close on its record (an Android preference holding a newline).
    const string XmlElement = XmlStart + @"(?>[\w.\-:]+)(?<=" + XmlValueNames + @")(?>[^<>]*)";
    static readonly Regex XmlOpen = Pattern(XmlElement + @"(?:$|(?<!/)>(?>\s*)$)" +
        @"|<(?>[\w.\-:]+)(?>[^<>]*?\s(?:[\w.\-]+:)?(?:key|name)\s*=\s*[""'](?>[^""'<>]*)(?<=" + XmlValueNames + @")[""'])(?>[^<>]*)(?:$|(?<!/)>(?>[^<]*)$)");
    // Element text that runs to the end of its record may continue on an
    // indented record. Unindented text after it is kept, as after
    // "--token <token>" in usage text.
    static readonly Regex XmlOpenText = Pattern(XmlElement + @"(?<!/)>(?>[^<]*)$");
    const string FieldNames = @"(?<![\w.\-])(?:" + Name + @"(?=(?:\(\))?[""']?\s*[:=])" + KeyNames + @"(?<end>)(?:\(\))?[""']?\s*[:=]\s*" +
                              // Short names count only as JSON members ({"pin": x, "pass": x}).
                              @"|(?<=(?:^|[{,])\s*"")(?:pass|pin)(?="")(?<end>)""\s*:\s*" +
                              @"|--" + Name + @"(?=(?:\(\))?[""']?\s)" + KeyNames + @"(?<end>)(?:\(\))?[""']?\s+" +
                              // PowerShell and other single-dash credential parameters
                              // (-Password x, -Token x, -ApiKey x, openssl -passin x).
                              @"|-\w*(?:password|passwd|passphrase|token|secret|apikey|credential)\s+|-pass(?:in|out)?\s+";
    static readonly Regex Fields = Pattern(FieldNames + ")");
    // user:password after curl -u/-U (--user and --proxy-user above), only on
    // curl command lines: elsewhere -u is a user ID (docker run -u 1000:1000)
    // or starts another option (-update:check).
    static readonly Regex CurlCommand = Pattern(@"\bcurl\b");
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
        Pattern(XmlStart + @"(?>[\w.\-:]+)(?<=" + XmlNames + @")(?>\s[^<>]*)?>[^<]*" +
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
    }
    public static string Redact(string line, string[] identities) {
        bool sensitive;
        return RedactLine(line, IdentityRules(identities), out sensitive, new Continuation());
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
    static string RedactLine(string line, Regex[] identities, out bool hasSensitiveField, Continuation open) {
        bool escapedQuotes;
        line = Normalize(line, out escapedQuotes);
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
            throw new InvalidDataException("Sensitive multiline content");
        // The value of an open credential element or entry may continue on the
        // next records, indented or not.
        if (XmlOpen.IsMatch(line))
            throw new InvalidDataException("Multiline sensitive element");
        Match firstField = NextField((CurlCommand.IsMatch(line) ? CurlFields : Fields).Match(line), line);
        bool labeled = firstField.Success && !open.PrivateKey;
        if (labeled && escapedQuotes)
            throw new InvalidDataException("Ambiguous escaped credential field");
        // Whether the last credential value of this record may continue on
        // an indented next record.
        hasSensitiveField = false;
        for (Match sensitive = firstField; labeled && sensitive.Success; sensitive = NextField(sensitive.NextMatch(), line)) {
            string value = line.Substring(sensitive.Index + sensitive.Length).Trim();
            // A physical continuation could otherwise be exported as a new,
            // unlabeled line. Omit the file when the boundary is ambiguous.
            if (value.Length == 0 || value.EndsWith("\\") ||
                ((value[0] == '\"' || value[0] == '\'') && value.IndexOf(value[0], 1) < 0) ||
                (value[0] == '[' && value.IndexOf(']') < 0) ||
                (value[0] == '{' && value.IndexOf('}') < 0))
                throw new InvalidDataException("Multiline sensitive field");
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
                    throw new InvalidDataException("Ambiguous quoted field");
                // A quoted value whose JSON member or XML element closes on
                // this record cannot continue on the next one, so indented
                // JSON and Android preferences files stay.
                tail = tail.TrimEnd();
                hasSensitiveField = !(tail.Length == 0 || tail[0] == ',' || tail[0] == '}' || tail[0] == ']' ||
                                      tail.EndsWith("/>", StringComparison.Ordinal) || (tail[0] == '>' && tail.IndexOf("</", StringComparison.Ordinal) >= 0));
            } else {
                hasSensitiveField = true;
            }
        }
        // A bare plural ending the record ("secrets:", "passwords =")
        // introduces values that may follow on the next records, and so may
        // credential element text that runs to the end of the record.
        if (BarePlural.IsMatch(line) || XmlOpenText.IsMatch(line)) hasSensitiveField = true;
        if (firstField.Success) line = line.Substring(0, firstField.Index) + "<filtered>";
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
    static string RedactRecord(string line, Regex[] identities, out bool sensitive, Continuation open) {
        Match stamp = Timestamp.Match(line);
        return stamp.Value + RedactLine(line.Substring(stamp.Length), identities, out sensitive, open);
    }
    // An indented record, an empty one or a YAML sequence item ("- x") may
    // continue the value of the record before it.
    static bool Continues(string text) {
        return text.Length == 0 || Char.IsWhiteSpace(text[0]) ||
               (text[0] == '-' && (text.Length == 1 || Char.IsWhiteSpace(text[1])));
    }
    public static void File(string source, string destination, string[] identities) {
        using (var input = new StreamReader(source, new UTF8Encoding(false, true), false))
        using (var output = new StreamWriter(destination, false, new UTF8Encoding(false))) {
            var line = new StringBuilder();
            Regex[] identityRules = IdentityRules(identities);
            bool sensitivePreviousLine = false;
            var open = new Continuation();
            int c;
            while ((c = input.Read()) != -1) {
                if (c == '\n') {
                    string text = line.ToString();
                    if (sensitivePreviousLine && Continues(text))
                        throw new InvalidDataException("Folded sensitive field");
                    output.WriteLine(RedactRecord(text, identityRules, out sensitivePreviousLine, open));
                    line.Length = 0;
                } else {
                    if ((c < 32 && c != '\r' && c != '\t') || c == 127 || line.Length >= 65536)
                        throw new InvalidDataException("Unsupported log text");
                    line.Append((char)c);
                }
            }
            if (line.Length != 0) {
                if (sensitivePreviousLine && Continues(line.ToString()))
                    throw new InvalidDataException("Folded sensitive field");
                output.WriteLine(RedactRecord(line.ToString(), identityRules, out sensitivePreviousLine, open));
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
    foreach ($file in Get-ChildItem -LiteralPath $Source -Recurse -File -Force | Sort-Object FullName) {
        # Rebuild collection reports: they can contain arbitrary filenames and
        # exception messages. Raw logcat and unknown/binary formats stay local.
        if ($file.Name -in @('collection.txt', 'collection.tsv', 'root-security.txt') -or
            $file.Name -notmatch '\.(log|txt|tsv)(\.\d+)?$') { $omitted++; continue }
        $count++
        # No source filename or directory becomes a ZIP entry name.
        $target = Join-Path $Destination ('log-{0:D4}.txt' -f $count)
        try { [GesherDiagnosticsFilter]::File($file.FullName, $target, $identities) }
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
        "Collection complete: $CollectionComplete",
        "Text files included: $($count - $failed)", "Files omitted by format/report policy: $omitted",
        "Files omitted after filtering failure: $failed")
    [IO.File]::WriteAllLines((Join-Path $Destination 'collection.txt'), [string[]]$summary, [Text.UTF8Encoding]::new($false))
    return $failed -eq 0
}
