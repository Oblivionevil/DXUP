using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;

namespace Dxup.Shared
{
    // DXUP's own record of game starts (%LOCALAPPDATA%\DXUP\starts.cfg,
    // util_start_guard.h): after two starts in a row that crashed, DXUP stays
    // out of the game (native = true) until the player turns it on again or
    // another DXUP version is installed.
    public static class StartGuard
    {
        public static string DefaultPath =>
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "DXUP", "starts.cfg");

        // The blocks of the file, each with its lines.
        static List<List<string>> Blocks(string path)
        {
            var blocks = new List<List<string>>();
            if (!File.Exists(path))
                return blocks;
            foreach (string line in File.ReadAllLines(path, Encoding.UTF8))
            {
                if (line.Trim().Equals("[game]", StringComparison.OrdinalIgnoreCase))
                    blocks.Add(new List<string>());
                else if (blocks.Count != 0 && line.Trim().Length != 0)
                    blocks[blocks.Count - 1].Add(line.Trim());
            }
            return blocks;
        }

        static string Value(List<string> block, string key)
        {
            foreach (string line in block)
            {
                int equals = line.IndexOf('=');
                if (equals > 0 && line.Substring(0, equals).Trim().Equals(key, StringComparison.OrdinalIgnoreCase))
                    return line.Substring(equals + 1).Trim();
            }
            return null;
        }

        static bool IsGame(List<string> block, string exePath) =>
            string.Equals(Value(block, "exe"), exePath, StringComparison.OrdinalIgnoreCase);

        // Whether DXUP stays out of the game since its starts failed.
        public static bool IsNative(string path, string exePath)
        {
            try { return Blocks(path).Any(block => IsGame(block, exePath) && Value(block, "native") == "true"); }
            catch (Exception) { return false; }
        }

        // What the file says about the game (for the diagnostic package).
        public static string Describe(string path, string exePath)
        {
            try { return string.Join("\r\n", Blocks(path).Where(block => IsGame(block, exePath)).SelectMany(block => block)); }
            catch (Exception) { return ""; }
        }

        // DXUP runs the game again: its starts count from zero.
        public static void Forget(string path, string exePath)
        {
            var text = new StringBuilder();
            foreach (var block in Blocks(path).Where(block => !IsGame(block, exePath)))
                text.Append("[game]\r\n").Append(string.Join("\r\n", block)).Append("\r\n\r\n");
            File.WriteAllText(path, text.ToString(), new UTF8Encoding(false));
        }
    }
}
