package com.luajava;

import java.io.*;
import org.jline.reader.*;

public class LuaJMain {
    static LuaRuntime L;
    static final String VERSION = System.getProperty("luajava.version", "dev");
    static final String NAME = System.getProperty("luajava.name", "LuaJavaNE");
    static final String URL = System.getProperty("luajava.url", "https://github.com/npp-zep/LuaJavaNE");

    public static void main(String[] args) {
        // --lib 必须在 LuaRuntime 创建前处理：先把 JAR 加入 JarLoader 的类加载器
        java.util.List<String> libs = new java.util.ArrayList<>();
        int i = 0;
        while (i < args.length) {
            if (args[i].equals("--lib")) {
                if (i + 1 >= args.length) {
                    System.err.println("luaj: --lib requires a comma-separated list of JAR/directory paths");
                    System.exit(2);
                }
                addLibs(libs, args[i + 1]);
                i += 2;
            } else if (args[i].startsWith("--lib=")) {
                addLibs(libs, args[i].substring("--lib=".length()));
                i++;
            } else {
                break;
            }
        }
        loadLibraries(libs);

        String[] rest = java.util.Arrays.copyOfRange(args, i, args.length);
        if (rest.length == 0) { try { repl(); } catch (IOException e) { System.err.println(e.getMessage()); } return; }
        String arg = rest[0];
        if (arg.equals("-e") && rest.length >= 2) {
            if (!execString(rest[1])) System.exit(1);
        }
        else if (arg.equals("-v") || arg.equals("--version")) { version(); }
        else if (arg.equals("-h") || arg.equals("--help")) { help(); }
        else {
            if (!execFile(rest[0], java.util.Arrays.copyOfRange(rest, 1, rest.length))) System.exit(1);
        }
    }

    static void addLibs(java.util.List<String> libs, String list) {
        for (String p : list.split(",")) {
            String path = p.trim();
            if (!path.isEmpty()) libs.add(path);
        }
    }

    static void loadLibraries(java.util.List<String> libs) {
        for (String path : libs) {
            try {
                JarLoader.load(path);
            } catch (IOException e) {
                System.err.println("luaj: cannot load library " + path + ": " + e.getMessage());
                System.exit(1);
            }
            for (String w : JarLoader.drainWarnings()) System.err.println("[LuaJavaNE] warning: " + w);
        }
    }

    static void version() {
        String buildTime = getBuildTime();
        String javaVer = System.getProperty("java.version");
        String javaVendor = System.getProperty("java.vendor");
        String osName = System.getProperty("os.name");
        String osArch = System.getProperty("os.arch");
        System.out.println(NAME + " " + VERSION + " (" + buildTime + ")");
        System.out.println("Lua version: " + getLuaVersion());
        System.out.println("[" + javaVendor + " JDK " + javaVer + " on " + osName + " " + osArch + "]");
        System.out.println("Built with: " + getCCVersion());
        System.out.println("Type \"help\", \"credits\" or \"license\" for more information.");
    }

    static String getLuaVersion() {
        LuaRuntime rt = null;
        try {
            rt = new LuaRuntime();
            rt.doString("_VERSION = _VERSION or 'unknown'");
            Object ver = rt.getGlobal("_VERSION");
            return ver != null ? ver.toString() : "unknown";
        } catch (Exception e) {
            return "unknown";
        } finally {
            if (rt != null) {
                try { rt.close(); } catch (Exception ignored) {}
            }
        }
    }

    static String getBuildTime() {
        try {
            java.util.jar.JarFile jar = new java.util.jar.JarFile("luajava.jar");
            java.util.jar.Manifest mf = jar.getManifest();
            if (mf != null && mf.getMainAttributes().getValue("Build-Time") != null) {
                return mf.getMainAttributes().getValue("Build-Time");
            }
            jar.close();
        } catch (Exception ignored) {}
        return new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss").format(new java.util.Date());
    }

    static String getCCVersion() {
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"cc", "--version"});
            java.io.BufferedReader r = new java.io.BufferedReader(new java.io.InputStreamReader(p.getInputStream()));
            String line = r.readLine();
            r.close();
            p.waitFor();
            return line != null ? line : "Unknown";
        } catch (Exception e) { return "Unknown"; }
    }

    static void help() {
        System.out.println("luaj - " + NAME + " " + VERSION + " (Lua + Java bidirectional engine)");
        System.out.println();
        System.out.println("Usage: luaj [options] [script.lua] [args...]");
        System.out.println();
        System.out.println("Options:");
        System.out.println("  -e <code>       execute Lua code");
        System.out.println("  --lib <a.jar,b.jar>");
        System.out.println("                  load JARs/directories before the Lua runtime starts");
        System.out.println("                  (comma separated; paths are resolved by the JAR loader)");
        System.out.println("  -v, --version   print version information");
        System.out.println("  -h, --help      show this help");
        System.out.println();
        System.out.println("REPL commands:");
        System.out.println("  \\q, \\quit      exit REPL");
        System.out.println("  \\h, \\help      show this help");
        System.out.println("  =expr           evaluate and print expression");
        System.out.println("  help, credits, license  show information");
        System.out.println();
        System.out.println("Examples:");
        System.out.println("  luaj -e \"print(1+1)\"");
        System.out.println("  luaj --lib \"libs/a.jar,libs/b.jar\" -e \"print(java.import('demo.Greeter').hi('lua'))\"");
        System.out.println("  luaj my_script.lua");
        System.out.println("  luaj -v");
        System.out.println();
        System.out.println("GitHub: " + URL);
    }

    static void helpRepl() {
        System.out.println("luaj - " + NAME + " " + VERSION + " (Lua + Java bidirectional engine)");
        System.out.println();
        System.out.println("REPL commands:");
        System.out.println("  \\q, \\quit      exit REPL");
        System.out.println("  \\h, \\help      show this help");
        System.out.println("  =expr           evaluate and print expression");
        System.out.println("  help, credits, license  show information");
        System.out.println();
        System.out.println("Examples:");
        System.out.println("  > 1+1");
        System.out.println("  2");
        System.out.println("  > java.import(\"java.lang.System\"):getProperty(\"java.version\")");
        System.out.println("  > =42 * 2");
        System.out.println("  84");
        System.out.println();
        System.out.println("GitHub: " + URL);
    }

    /**
     * 执行 -e 代码；脚本执行期错误返回 false（调用方据此设置退出码）。
     */
    static boolean execString(String code) {
        LuaRuntime rt = new LuaRuntime();
        rt.doString("java = require 'java'");
        boolean ok = true;
        try { rt.doString(code); } catch (Exception e) { System.err.println(e.getMessage()); ok = false; }
        rt.close();
        return ok;
    }

    /**
     * 执行脚本文件；文件打不开或执行期错误返回 false。
     */
    static boolean execFile(String path, String[] args) {
        LuaRuntime rt = new LuaRuntime();
        rt.doString("java = require 'java'");
        rt.doString("arg = {}");
        rt.setGlobal("arg0", path);
        for (int i = 0; i < args.length; i++) rt.setGlobal("arg" + (i + 1), args[i]);
        boolean ok = true;
        try { rt.doFile(path); } catch (Exception e) { System.err.println(e.getMessage()); ok = false; }
        rt.close();
        return ok;
    }

    static void repl() throws IOException {
        L = new LuaRuntime();
        L.doString("java = require 'java'");
        version();
        System.out.println();
        LineEditor editor = new LineEditor();
        while (true) {
            String input;
            try { input = editor.readLine("> "); }
            catch (UserInterruptException e) { System.out.println("^C"); continue; }
            catch (EndOfFileException e) { System.out.println(); break; }
            if (input == null) break;

            // 命令与 "=expr" 只在单行输入时生效；多行块按原样交给 Lua
            boolean singleLine = !input.contains("\n");
            String stripped = input.strip();
            if (stripped.isEmpty()) continue;

            if (singleLine) {
                if (stripped.equals("\\q") || stripped.equals("\\quit")) break;

                if (stripped.equals("\\h") || stripped.equals("\\help") || stripped.equals("help")) {
                    helpRepl();
                    continue;
                }
                if (stripped.equals("\\credits") || stripped.equals("credits")) {
                    showCredits();
                    continue;
                }
                if (stripped.equals("\\license") || stripped.equals("license")) {
                    showLicense();
                    continue;
                }
                if (stripped.startsWith("=")) {
                    input = "io.write(tostring(" + stripped.substring(1) + "), '\\n'); io.flush()";
                }
            }

            try { L.doString(input); } catch (RuntimeException e) { System.err.println(e.getMessage()); }
        }
        L.close();
    }

    static void showCredits() {
        System.out.println(NAME + " " + VERSION + " - Lua + Java bidirectional engine");
        System.out.println("Credits:");
        System.out.println("  Project Lead: npp-zep");
        System.out.println("  Built on LuaJava - Lua scripting for Java");
        System.out.println("  Uses JLine for REPL line editing");
        System.out.println(URL);
    }

    static void showLicense() {
        // 获取 luaj.sh 所在目录的 LICENSE 文件
        String scriptDir = getScriptDirectory();
        File licenseFile = new File(scriptDir, "LICENSE");
        
        if (!licenseFile.exists()) {
            System.err.println("License file not found: " + licenseFile.getAbsolutePath());
            System.err.println("Default license: MIT License");
            System.err.println("See " + URL + " for license information.");
            return;
        }

        try (BufferedReader reader = new BufferedReader(new FileReader(licenseFile))) {
            String line;
            while ((line = reader.readLine()) != null) {
                System.out.println(line);
            }
        } catch (IOException e) {
            System.err.println("Error reading LICENSE file: " + e.getMessage());
        }
    }

    static String getScriptDirectory() {
        String path = System.getProperty("luaj.script.path");
        if (path != null && !path.isEmpty()) {
            return new File(path).getParent();
        }
        
        // 尝试从类路径获取
        String classPath = System.getProperty("java.class.path");
        if (classPath != null) {
            String[] paths = classPath.split(File.pathSeparator);
            for (String p : paths) {
                File f = new File(p);
                if (f.getName().equals("luajava.jar") || f.getName().contains("luajava")) {
                    return f.getParent();
                }
            }
        }
        
        // 默认返回当前目录
        return System.getProperty("user.dir");
    }
}