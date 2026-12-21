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
    const string Keys = @"[\w.\-]*(?:token|secret|password|passwd|cookie|authorization|auth|credential|credentials|sessionid|session_id|apikey|api_key|api-key|email|phone|ssid|bssid|username|user_name|user|account|android[_ -]?id|reg[_ -]?ids?|registration[_ -]?ids?|sid|imei|imsi|serial|device[_ -]?id|computername|hostname|name|address|latitude|longitude)(?:\(\))?[""']?";
    static readonly Regex Fields = Pattern(@"(?<![\w.\-])(?:" + Keys + @"\s*[:=]\s*|--" + Keys + @"\s+)");
    static readonly Regex PrivateKey = Pattern(@"-----BEGIN [A-Z ]*PRIVATE KEY-----");
    static readonly Regex BareScheme = Pattern(@"\b(?:Bearer|Basic|account64)\s*$");
    static readonly Regex[] Rules = new Regex[] {
        Pattern(@"\beyJ[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\b"),
        Pattern(@"\b(?:ya29\.|aas_et/|oauth2_4/|1//)[^\s<>""']+"),
        Pattern(@"\b(?:Bearer|Basic)\s+.*|\baccount64\s+.*"),
        Pattern(@"\b(?:[A-Z][A-Z0-9+.-]*://|mailto:|tel:).*"),
        // A path may contain spaces and unquoted personal document names.
        // Keep the diagnostic before it; discard the entire path-bearing tail.
        Pattern(@"(?:\b[A-Z]:[\\/]|\\\\|\\(?:Device\\|Users\\|\?\?\\)|(?<!\w)[\p{L}\p{N}_.-]+\\|(?<![\w/])/(?![/*])).*"),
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
        "ya29.", "1//", "eyJ", "aas_et/", "oauth2_4/", "APA91b", "Bearer ", "PRIVATE KEY"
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
    public static string Redact(string line, string[] identities) {
        bool sensitive, wrapped = false;
        return RedactLine(line, IdentityRules(identities), out sensitive, ref wrapped);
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
    static string RedactLine(string line, Regex[] identities, out bool hasSensitiveField, ref bool encodedContinues) {
        bool escapedQuotes;
        line = Normalize(line, out escapedQuotes);
        // A wrapped encoded block continues on this record: its trailing run
        // is part of the same value, however short. Decide whether the block
        // continues on the next record before any rule changes this one.
        bool continuation = encodedContinues;
        encodedContinues = EndsWrappedEncoding(line);
        if (continuation) line = EncodedTail.Replace(line, "<filtered>", 1);
        if (PrivateKey.IsMatch(line) || BareScheme.IsMatch(line))
            throw new InvalidDataException("Sensitive multiline content");
        Match firstField = Fields.Match(line);
        hasSensitiveField = firstField.Success;
        if (hasSensitiveField && escapedQuotes)
            throw new InvalidDataException("Ambiguous escaped credential field");
        for (Match sensitive = firstField; sensitive.Success; sensitive = sensitive.NextMatch()) {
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
                if (tail.Length != 0 && tail[0] != ',' && tail[0] != '}' && tail[0] != ']')
                    throw new InvalidDataException("Ambiguous quoted field");
            }
        }
        if (hasSensitiveField) line = line.Substring(0, firstField.Index) + "<filtered>";
        // Before other rules split a run into fragments shorter than the limit.
        line = RedactEncoded(line);
        foreach (Regex rule in Rules) line = rule.Replace(line, "<filtered>");
        // Match structural keys/addresses first. A local username such as
        // 'user' must not hide a field name or break email matching.
        foreach (Regex identity in identities) line = identity.Replace(line, "<identity>");
        return line;
    }
    static readonly Regex Timestamp = new Regex(@"^(?:\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}|\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})?)");
    static string RedactRecord(string line, Regex[] identities, out bool sensitive, ref bool encodedContinues) {
        Match stamp = Timestamp.Match(line);
        return stamp.Value + RedactLine(line.Substring(stamp.Length), identities, out sensitive, ref encodedContinues);
    }
    public static void File(string source, string destination, string[] identities) {
        using (var input = new StreamReader(source, new UTF8Encoding(false, true), false))
        using (var output = new StreamWriter(destination, false, new UTF8Encoding(false))) {
            var line = new StringBuilder();
            Regex[] identityRules = IdentityRules(identities);
            bool sensitivePreviousLine = false, encodedContinues = false;
            int c;
            while ((c = input.Read()) != -1) {
                if (c == '\n') {
                    string text = line.ToString();
                    if (sensitivePreviousLine && (text.Length == 0 || Char.IsWhiteSpace(text[0])))
                        throw new InvalidDataException("Folded sensitive field");
                    output.WriteLine(RedactRecord(text, identityRules, out sensitivePreviousLine, ref encodedContinues));
                    line.Length = 0;
                } else {
                    if ((c < 32 && c != '\r' && c != '\t') || c == 127 || line.Length >= 65536)
                        throw new InvalidDataException("Unsupported log text");
                    line.Append((char)c);
                }
            }
            if (line.Length != 0) {
                if (sensitivePreviousLine && Char.IsWhiteSpace(line[0]))
                    throw new InvalidDataException("Folded sensitive field");
                output.WriteLine(RedactRecord(line.ToString(), identityRules, out sensitivePreviousLine, ref encodedContinues));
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
        'Known credentials, long encoded data, local identities, paths, URLs, contacts and device/network identifiers are filtered.',
        'Original filenames, raw logcat, unknown formats and original collection reports are omitted.',
        'Full diagnostics remain available separately for private troubleshooting.',
        "Collected UTC: $([DateTime]::UtcNow.ToString('o'))",
        "Collection complete: $CollectionComplete",
        "Text files included: $($count - $failed)", "Files omitted by format/report policy: $omitted",
        "Files omitted after filtering failure: $failed")
    [IO.File]::WriteAllLines((Join-Path $Destination 'collection.txt'), [string[]]$summary, [Text.UTF8Encoding]::new($false))
    return $failed -eq 0
}
