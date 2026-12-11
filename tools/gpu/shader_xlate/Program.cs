// shader_xlate: translate the game's Maxwell programs to SPIR-V with the Ryubing shader translator, ahead of time.
// Adapted from Program.cs of a SPIR-V harness (MIT, see THIRD-PARTY-NOTICES.md); changes: the job directory of
// tools/gpu/shader_archives.py, the stage taken from the job, headerless compute code, the shader pack written for
// runtime/gpu, input/output reflection, and a result table for the census.
//
//   shader_xlate --jobs <dir> --out <pack> [--threads 2] [--spirv-val <exe>] [--no-retry] [--report <dir>]
//   shader_xlate --one <code.bin> <ctrl.bin> <stage> [-o out.spv] [--glsl]
//   shader_xlate --alpha-test <in.spv> <out.spv>     (the alpha test pass alone, for runtime/gpu's test shaders)
//
// The control section gives the program start (+0x708), the constant data (+0x6fc size, +0x700 offset) that NVN
// binds as c[1], and the compute work group (+0x748..+0x750) and shared memory size (+0x754).

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;

namespace ShaderXlate
{
    sealed record Job(string Key, string Stage, string Group, int Uses);

    sealed class Result
    {
        public string Key, Group, Stage, Status = "?", Error = "", ValError = "";
        public int Uses, SpvBytes;
        public double Ms;
        public List<string> Messages = new();
        public string Queries = "";
        public byte[] Record;   // the pack record (Pack.cs), when translated
    }

    static class Program
    {
        static readonly TimeSpan Timeout = TimeSpan.FromSeconds(120);
        static bool NoRetry;

        static int Main(string[] args)
        {
            NoRetry = args.Contains("--no-retry");
            try
            {
                if (args.Length >= 4 && args[0] == "--one") return One(args);
                if (args.Length == 3 && args[0] == "--alpha-test")
                {
                    byte[] tested = AlphaTest.Add(File.ReadAllBytes(args[1]));
                    if (tested == null) { Console.Error.WriteLine("shader_xlate: no float colour target 0 or support buffer"); return 1; }
                    File.WriteAllBytes(args[2], tested);
                    return 0;
                }
                if (args.Contains("--jobs")) return Batch(args);
            }
            catch (ArgumentException e)
            {
                Console.Error.WriteLine(e.Message);
            }
            Console.Error.WriteLine("usage: shader_xlate --jobs <dir> --out <pack> [--threads N] [--spirv-val <exe>] [--no-retry] [--report <dir>]\n" +
                                    "       shader_xlate --one <code.bin> <ctrl.bin> <vertex|pixel|geometry|compute> [-o out.spv] [--glsl]\n" +
                                    "       shader_xlate --alpha-test <in.spv> <out.spv>");
            return 2;
        }

        static string Opt(string[] args, string name, string def)
        {
            int i = Array.IndexOf(args, name);
            return i >= 0 && i + 1 < args.Length ? args[i + 1] : def;
        }

        static int One(string[] args)
        {
            bool glsl = args.Contains("--glsl");
            string output = Opt(args, "-o", Path.ChangeExtension(args[1], glsl ? ".glsl" : ".spv"));
            Result r = Translate(File.ReadAllBytes(args[1]), File.ReadAllBytes(args[2]), args[3], out byte[] spv, glsl);
            if (spv != null) File.WriteAllBytes(output, spv);
            Console.WriteLine($"{r.Stage} {r.Status} {r.SpvBytes} bytes {r.Ms:F1} ms -> {(spv != null ? output : "-")}");
            foreach (string m in r.Messages) Console.WriteLine($"translator: {m}");
            if (r.Error != "") Console.WriteLine($"error: {r.Error}");
            return spv != null ? 0 : 1;
        }

        static ShaderStage StageOf(string name) => name switch
        {
            "vertex" => ShaderStage.Vertex,
            "pixel" => ShaderStage.Fragment,
            "geometry" => ShaderStage.Geometry,
            "hull" => ShaderStage.TessellationControl,
            "domain" => ShaderStage.TessellationEvaluation,
            "compute" => ShaderStage.Compute,
            _ => throw new ArgumentException($"unknown stage {name}"),
        };

        // One program through the translator. Never throws: failures are recorded in the result.
        static Result Translate(byte[] code, byte[] ctrl, string stageName, out byte[] spv, bool glsl = false)
        {
            Result r = new() { Stage = stageName };
            spv = null;
            ShaderStage stage = StageOf(stageName);
            int start = BitConverter.ToInt32(ctrl, 0x708);
            int constSize = BitConverter.ToInt32(ctrl, 0x6fc);
            int constOff = BitConverter.ToInt32(ctrl, 0x700);
            Stopwatch sw = Stopwatch.StartNew();
            // Attempt 1: the translator as an emulator runs it. Attempt 2, only after an exception: DebugMode, which
            // turns off expression propagation; that pass folds the temporaries made for SPIR-V call arguments back
            // into the call, and the SPIR-V back end then throws in GenerateCall. Status "ok-retry".
            for (int attempt = 1; attempt <= (glsl || NoRetry ? 1 : 2); attempt++)
            {
                GpuAccessor gpu = new(code, constOff, constSize, stage, ctrl);
                TranslationFlags flags = (stage == ShaderStage.Compute ? TranslationFlags.Compute : TranslationFlags.None) |
                                         (attempt == 2 ? TranslationFlags.DebugMode : TranslationFlags.None);
                TranslationOptions options = new(glsl ? TargetLanguage.Glsl : TargetLanguage.Spirv, TargetApi.Vulkan, flags);
                try
                {
                    ShaderProgram program = Translator.CreateContext((ulong)start, gpu, options).Translate();
                    spv = glsl ? Encoding.UTF8.GetBytes(program.Code) : program.BinaryCode;
                    if (!glsl && spv != null && program.Info.Images.Count > 0) spv = AddImageWithoutFormatCapabilities(spv);
                    // The stages before the rasterizer: depth remap behind a specialization constant (DepthRemap.cs).
                    bool depthRemap = false;
                    if (!glsl && spv != null && stage is ShaderStage.Vertex or ShaderStage.TessellationEvaluation or ShaderStage.Geometry)
                    {
                        byte[] remapped = DepthRemap.Add(spv);
                        if (remapped != null) (spv, depthRemap) = (remapped, true);
                    }
                    // Fragment programs: NVN's alpha test, driven by the support buffer (AlphaTest.cs).
                    bool alphaTest = false;
                    if (!glsl && spv != null && stage == ShaderStage.Fragment)
                    {
                        byte[] tested = AlphaTest.Add(spv);
                        if (tested != null) (spv, alphaTest) = (tested, true);
                    }
                    r.SpvBytes = spv?.Length ?? 0;
                    r.Status = spv == null ? "no-output" : attempt == 1 ? "ok" : "ok-retry";
                    if (!glsl && spv != null) r.Record = Pack.Record(program.Info, spv, ctrl, attempt == 2, depthRemap, alphaTest);
                }
                catch (Exception e)
                {
                    r.Status = "exception";
                    r.Error = $"{e.GetType().Name}: {e.Message}";
                    string frame = e.StackTrace?.Split('\n').FirstOrDefault(l => l.Contains("Ryujinx.Graphics.Shader"))?.Trim();
                    if (frame != null) r.Error += $" @ {Regex.Replace(frame, @" in (/|[A-Za-z]:\\).*", "")}";
                }
                lock (gpu.Messages) r.Messages = gpu.Messages.Distinct().ToList();
                r.Queries = string.Join(',', gpu.DrawTimeQueries);
                if (r.Status != "exception") break;
            }
            r.Ms = sw.Elapsed.TotalMilliseconds;
            return r;
        }

        // Storage images declared without a format need the two "WithoutFormat" capabilities, which the translator
        // does not emit. Capabilities come first in a module, so right after the 5-word header is a valid place.
        static byte[] AddImageWithoutFormatCapabilities(byte[] spv)
        {
            const uint OpCapability = 17, ReadWithoutFormat = 55, WriteWithoutFormat = 56;
            uint[] extra = [(2u << 16) | OpCapability, ReadWithoutFormat, (2u << 16) | OpCapability, WriteWithoutFormat];
            byte[] result = new byte[spv.Length + extra.Length * 4];
            Array.Copy(spv, result, 20);
            Buffer.BlockCopy(extra, 0, result, 20, extra.Length * 4);
            Array.Copy(spv, 20, result, 20 + extra.Length * 4, spv.Length - 20);
            return result;
        }

        static List<Job> LoadJobs(string dir)
        {
            List<Job> jobs = new();
            foreach (string line in File.ReadLines(Path.Combine(dir, "jobs.tsv")).Skip(1))
            {
                string[] f = line.Split('\t');
                if (f.Length >= 4) jobs.Add(new Job(f[0], f[1], f[2], int.Parse(f[3])));
            }
            return jobs;
        }

        static int Batch(string[] args)
        {
            string dir = Opt(args, "--jobs", null);
            string outPath = Opt(args, "--out", null) ?? throw new ArgumentException("--out is required");
            string report = Opt(args, "--report", Path.GetDirectoryName(Path.GetFullPath(outPath)));
            int threads = int.Parse(Opt(args, "--threads", "2"));
            string spirvVal = Opt(args, "--spirv-val", null);
            List<Job> jobs = LoadJobs(dir);
            Console.WriteLine($"{jobs.Count} programs, {threads} threads, spirv-val {(spirvVal ?? "off")}");

            ConcurrentBag<Result> results = new();
            int done = 0;
            Stopwatch total = Stopwatch.StartNew();
            string tmp = Path.Combine(report, "spv-tmp");
            if (spirvVal != null) Directory.CreateDirectory(tmp);
            Parallel.ForEach(jobs, new ParallelOptions { MaxDegreeOfParallelism = threads }, job =>
            {
                byte[] code = File.ReadAllBytes(Path.Combine(dir, $"code_{job.Key}.bin"));
                byte[] ctrl = File.ReadAllBytes(Path.Combine(dir, $"ctrl_{job.Key}.bin"));
                Result r;
                byte[] spv = null;
                // A translator bug could loop forever: run on a task so a stuck program is reported, not waited on.
                Task<(Result, byte[])> t = Task.Run(() => (Translate(code, ctrl, job.Stage, out byte[] s), s));
                if (t.Wait(Timeout)) (r, spv) = t.Result;
                else r = new Result { Stage = job.Stage, Status = "timeout", Error = $"no result after {Timeout.TotalSeconds} s" };
                r.Key = job.Key;
                r.Group = job.Group;
                r.Uses = job.Uses;
                if (spv != null && spirvVal != null)
                {
                    string path = Path.Combine(tmp, job.Key + ".spv");
                    File.WriteAllBytes(path, spv);
                    r.ValError = RunSpirvVal(spirvVal, path);
                    File.Delete(path);
                    if (r.ValError != "") r.Status = "invalid";
                }
                results.Add(r);
                int n = Interlocked.Increment(ref done);
                if (n % 500 == 0) Console.WriteLine($"  {n}/{jobs.Count}  {total.Elapsed.TotalSeconds:F0} s");
            });
            if (spirvVal != null) Directory.Delete(tmp, true);

            List<Result> all = results.OrderBy(r => r.Key, StringComparer.Ordinal).ToList();
            int packed = Pack.Write(outPath, all.Where(r => r.Record != null && r.Status != "invalid")
                                               .Select(r => (r.Key, r.Record)));
            Directory.CreateDirectory(report);
            WriteResults(Path.Combine(report, "results.tsv"), all);
            string summary = Summarize(all, total.Elapsed, packed, spirvVal != null);
            File.WriteAllText(Path.Combine(report, "summary.txt"), summary);
            Console.Write(summary);
            return all.All(r => r.Record != null) ? 0 : 1;
        }

        static string RunSpirvVal(string tool, string path)
        {
            ProcessStartInfo psi = new(tool, ["--target-env", "vulkan1.2", path])
            {
                RedirectStandardError = true,
                RedirectStandardOutput = true,
            };
            using Process p = Process.Start(psi);
            string err = p.StandardError.ReadToEnd() + p.StandardOutput.ReadToEnd();
            p.WaitForExit();
            if (p.ExitCode == 0) return "";
            return (err.Split('\n').FirstOrDefault(l => l.StartsWith("error")) ?? err.Split('\n')[0]).Trim();
        }

        static void WriteResults(string path, List<Result> all)
        {
            using StreamWriter w = new(path) { NewLine = "\n" };
            w.WriteLine("key\tgroup\tstage\tuses\tstatus\tms\tspv_bytes\ttranslator_messages\terror\tdraw_time_queries");
            foreach (Result r in all)
            {
                string err = (r.Error + " " + r.ValError).Trim().Replace('\t', ' ').Replace('\n', ' ');
                w.WriteLine($"{r.Key}\t{r.Group}\t{r.Stage}\t{r.Uses}\t{r.Status}\t{r.Ms:F1}\t{r.SpvBytes}\t" +
                            $"{string.Join(" | ", r.Messages).Replace('\t', ' ')}\t{err}\t{r.Queries}");
            }
        }

        static string Normalize(string s) => Regex.Replace(Regex.Replace(s, @"0x[0-9A-Fa-f]+", "0x#"), @"\b\d+\b", "#");

        static string Summarize(List<Result> all, TimeSpan elapsed, int packed, bool validated)
        {
            StringBuilder sb = new();
            sb.AppendLine($"programs {all.Count} (stages using them: {all.Sum(r => r.Uses)}), {elapsed.TotalSeconds:F0} s, " +
                          $"spirv-val {(validated ? "vulkan1.2" : "not run")}, {packed} in the pack");
            sb.AppendLine();
            sb.AppendLine("status        programs   stages   (per stage kind)");
            foreach (var g in all.GroupBy(r => r.Status).OrderByDescending(g => g.Count()))
            {
                string kinds = string.Join(", ", g.GroupBy(r => r.Stage).OrderBy(k => k.Key).Select(k => $"{k.Key} {k.Count()}"));
                sb.AppendLine($"{g.Key,-12} {g.Count(),9} {g.Sum(r => r.Uses),8}   ({kinds})");
            }
            sb.AppendLine();
            sb.AppendLine("per group (programs: ok / ok-retry / invalid / exception / timeout)");
            foreach (var g in all.GroupBy(r => r.Group).OrderBy(g => g.Key))
                sb.AppendLine($"  {g.Key,-14} {g.Count(),6}: {g.Count(r => r.Status == "ok")} / {g.Count(r => r.Status == "ok-retry")} / " +
                              $"{g.Count(r => r.Status == "invalid")} / {g.Count(r => r.Status == "exception")} / {g.Count(r => r.Status == "timeout")}");
            void Top(string title, IEnumerable<string> items, int n = 25)
            {
                var groups = items.GroupBy(Normalize).OrderByDescending(g => g.Count()).ToList();
                if (groups.Count == 0) return;
                sb.AppendLine();
                sb.AppendLine(title);
                foreach (var g in groups.Take(n)) sb.AppendLine($"  {g.Count(),6}  {g.First()}");
                if (groups.Count > n) sb.AppendLine($"  ... {groups.Count - n} more kinds");
            }
            Top("exceptions, first attempt included (by message)", all.Where(r => r.Error != "").Select(r => r.Error));
            Top("spirv-val errors (first error, by message)", all.Where(r => r.ValError != "").Select(r => r.ValError));
            Top("translator messages (programs reporting them)", all.SelectMany(r => r.Messages));
            Top("draw-time queries (programs making them)", all.SelectMany(r => r.Queries.Split(',', StringSplitOptions.RemoveEmptyEntries)));
            return sb.ToString();
        }
    }
}
