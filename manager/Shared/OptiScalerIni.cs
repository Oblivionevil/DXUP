using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace Dxup.Shared
{
    // A game's OptiScaler.ini, edited in place: values are found by [section]
    // and key (OptiScaler has several keys of the same name, "Enabled" in
    // [FrameGen], [DLSS], [OutputScaling] and [CAS]), comments and every other
    // line stay as they are. "auto" is OptiScaler's own default. A key that
    // is not in the file is added at the end of its section, a section that
    // is not there at the end of the file.
    public sealed class OptiScalerIni
    {
        public const string FileName = "OptiScaler.ini";
        public const string Auto = "auto";

        readonly List<string> m_lines;
        readonly string m_newLine;

        OptiScalerIni(List<string> lines, string newLine)
        {
            m_lines = lines;
            m_newLine = newLine;
        }

        public static string PathIn(string gameDir) => Path.Combine(gameDir, FileName);

        public static OptiScalerIni Parse(string text)
        {
            string newLine = text.Contains("\r\n") ? "\r\n" : "\n";
            var lines = new List<string>(text.Replace("\r\n", "\n").Split('\n'));
            // The text's last line break makes an empty last entry: kept out.
            if (lines.Count > 0 && lines[lines.Count - 1].Length == 0)
                lines.RemoveAt(lines.Count - 1);
            return new OptiScalerIni(lines, newLine);
        }

        // The game's file, or an empty one when it has none.
        public static OptiScalerIni Load(string gameDir)
        {
            string path = PathIn(gameDir);
            return Parse(File.Exists(path) ? File.ReadAllText(path) : "");
        }

        public override string ToString()
        {
            var text = new StringBuilder();
            foreach (string line in m_lines)
                text.Append(line).Append(m_newLine);
            return text.ToString();
        }

        // Written next to the old file and swapped in (no half-written file).
        public void Save(string gameDir)
        {
            string path = PathIn(gameDir);
            string temp = path + ".dxup-tmp";
            File.WriteAllText(temp, ToString(), new UTF8Encoding(false));
            if (File.Exists(path))
                File.Replace(temp, path, null);
            else
                File.Move(temp, path);
        }

        static string SectionOf(string line)
        {
            string trimmed = line.Trim();
            return trimmed.Length > 2 && trimmed[0] == '[' && trimmed[trimmed.Length - 1] == ']'
                ? trimmed.Substring(1, trimmed.Length - 2).Trim() : null;
        }

        // Whether the line sets the key; its value (comments after ';' cut off).
        static bool IsKey(string line, string key, out string value)
        {
            value = null;
            string trimmed = line.TrimStart();
            if (trimmed.StartsWith(";") || trimmed.StartsWith("#"))
                return false;
            int equals = trimmed.IndexOf('=');
            if (equals <= 0 || !string.Equals(trimmed.Substring(0, equals).Trim(), key, StringComparison.OrdinalIgnoreCase))
                return false;
            value = trimmed.Substring(equals + 1);
            int comment = value.IndexOf(';');
            if (comment >= 0)
                value = value.Substring(0, comment);
            value = value.Trim();
            return true;
        }

        // The line of the key in the section, and where the section ends.
        int Find(string section, string key, out int sectionEnd)
        {
            sectionEnd = -1;
            bool inside = false;
            for (int i = 0; i < m_lines.Count; i++)
            {
                string name = SectionOf(m_lines[i]);
                if (name != null)
                {
                    if (inside)
                        return -1;
                    inside = string.Equals(name, section, StringComparison.OrdinalIgnoreCase);
                    if (inside)
                        sectionEnd = i + 1;
                    continue;
                }
                if (!inside)
                    continue;
                if (IsKey(m_lines[i], key, out _))
                    return i;
                if (m_lines[i].Trim().Length > 0)
                    sectionEnd = i + 1;
            }
            return -1;
        }

        // The value, "auto" when the file does not set it.
        public string Get(string section, string key)
        {
            int line = Find(section, key, out _);
            if (line < 0 || !IsKey(m_lines[line], key, out string value) || value.Length == 0)
                return Auto;
            return value;
        }

        public void Set(string section, string key, string value)
        {
            if (string.IsNullOrWhiteSpace(value))
                value = Auto;
            int line = Find(section, key, out int sectionEnd);
            if (line >= 0)
            {
                string old = m_lines[line];
                int equals = old.IndexOf('=');
                // OptiScaler writes "Key = value" (its own saves) or "Key=value".
                string spacing = equals + 1 < old.Length && old[equals + 1] == ' ' ? " " : "";
                string before = old.Substring(0, equals).TrimEnd();
                m_lines[line] = before + (spacing.Length > 0 ? " = " : "=") + value;
                return;
            }
            if (sectionEnd < 0)
            {
                if (m_lines.Count > 0 && m_lines[m_lines.Count - 1].Trim().Length > 0)
                    m_lines.Add("");
                m_lines.Add("[" + section + "]");
                m_lines.Add(key + " = " + value);
                return;
            }
            m_lines.Insert(sectionEnd, key + " = " + value);
        }
    }
}
