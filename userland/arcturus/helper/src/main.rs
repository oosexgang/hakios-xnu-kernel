use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process;

use arcturus_helper::{
    analyze_log_str, doctor_check, inspect_cache_dir, prune_stale_generations, WarmupStatus,
};

fn usage() {
    eprintln!(
        "arcturus-helper: cache, warmup, log, and workspace helper for Arcturus Engine\n\n\
         USAGE:\n\
         \tarcturus-helper cache [--dir PATH] [--prune] [--keep GEN]\n\
         \tarcturus-helper status [--file PATH]\n\
         \tarcturus-helper log <LOG_FILE>\n\
         \tarcturus-helper doctor [--repo PATH]"
    );
}

fn default_cache_dir() -> PathBuf {
    for candidate in [
        "/private/var/db/arcturus-engine-cache/501",
        "/private/var/db/arcturus-engine-cache",
        "/private/var/tmp/arcturus-engine-cache",
    ] {
        let p = Path::new(candidate);
        if p.is_dir() {
            return p.to_path_buf();
        }
    }
    PathBuf::from("/private/var/db/arcturus-engine-cache")
}

fn cmd_cache(args: &[String]) -> i32 {
    let mut dir = default_cache_dir();
    let mut prune = false;
    let mut keep: Option<String> = None;
    let mut i = 0;

    while i < args.len() {
        match args[i].as_str() {
            "--dir" => {
                i += 1;
                if i >= args.len() {
                    eprintln!("missing path after --dir");
                    return 2;
                }
                dir = PathBuf::from(&args[i]);
            }
            "--prune" => prune = true,
            "--keep" => {
                i += 1;
                if i >= args.len() {
                    eprintln!("missing generation hex after --keep");
                    return 2;
                }
                keep = Some(args[i].clone());
            }
            other => {
                eprintln!("unknown flag for cache: {other}");
                return 2;
            }
        }
        i += 1;
    }

    if prune {
        match prune_stale_generations(&dir, keep.as_deref()) {
            Ok((retained, removed)) => {
                println!("pruned {removed} stale entries (kept generation {retained})");
            }
            Err(e) => {
                eprintln!("arcturus-helper cache: {e}");
                return 1;
            }
        }
    }

    match inspect_cache_dir(&dir) {
        Ok(s) => {
            println!("dir:        {}", s.dir.display());
            println!("stages:     {}", s.stage_count);
            println!("kernels:    {}", s.kernel_count);
            println!("folds:      {}", s.fold_count);
            println!("other:      {}", s.other_count);
            println!("bad_magic:  {}", s.invalid_magic_count);
            println!("total_kb:   {:.1}", s.total_bytes as f64 / 1024.0);
            for (gen, count) in &s.by_generation {
                println!("gen {gen}: {count} entries");
            }
            if s.invalid_magic_count > 0 { 1 } else { 0 }
        }
        Err(e) => {
            eprintln!("arcturus-helper cache: {e}");
            1
        }
    }
}

fn cmd_status(args: &[String]) -> i32 {
    let mut file = PathBuf::from("/private/var/tmp/arcturus_warmup.status");
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--file" => {
                i += 1;
                if i >= args.len() {
                    eprintln!("missing path after --file");
                    return 2;
                }
                file = PathBuf::from(&args[i]);
            }
            other => {
                eprintln!("unknown flag for status: {other}");
                return 2;
            }
        }
        i += 1;
    }

    let raw = match fs::read_to_string(&file) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("arcturus-helper status: failed to read {}: {e}", file.display());
            return 1;
        }
    };

    match WarmupStatus::parse(&raw) {
        Ok(st) => {
            let state = if st.running {
                "compiling"
            } else if st.total > 0 && st.done >= st.total {
                "ready"
            } else {
                "waiting"
            };
            println!(
                "[{state}] {}/{} ({:.1}%), folds={}, stage={}",
                st.done,
                st.total,
                st.percent(),
                st.folds,
                st.label
            );
            0
        }
        Err(e) => {
            eprintln!("arcturus-helper status: {e}");
            1
        }
    }
}

fn cmd_log(args: &[String]) -> i32 {
    let Some(path) = args.first() else {
        eprintln!("usage: arcturus-helper log <LOG_FILE>");
        return 2;
    };
    let text = match fs::read_to_string(path) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("arcturus-helper log: failed to read {path}: {e}");
            return 1;
        }
    };
    let m = analyze_log_str(&text);
    println!("hud_attached:      {}", m.hud_attached);
    println!("start_tapped:      {}", m.start_tapped);
    if let Some((stages, folds)) = m.preloaded_stages {
        println!("preloaded:         {stages} stages ({folds} folds)");
    } else {
        println!("preloaded:         none");
    }
    println!("fps_windows:       {}", m.fps_windows);
    if let (Some(min), Some(max)) = (m.fps_min, m.fps_max) {
        println!("fps_range:         {min:.1} .. {max:.1}");
    }
    println!("max_spike_ms:      {}", m.max_frame_spike_ms);
    println!("frames_over_20ms:  {}", m.frames_over_20ms);
    println!("frames_over_34ms:  {}", m.frames_over_34ms);
    if let Some(t) = m.peak_temp_c {
        println!("peak_temp_c:       {t:.1}");
    }
    println!("thermal_throttles: {}", m.thermal_throttles);
    println!("peak_timer_traps:  {}/s", m.peak_trapped_timers_per_sec);
    println!("kernel_compiles:   {}", m.kernel_compiles);
    println!("mad_crashes:       {}", m.mad_crashes);
    0
}

fn cmd_doctor(args: &[String]) -> i32 {
    let mut repo = env::current_dir().unwrap_or_else(|_| PathBuf::from("."));
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--repo" => {
                i += 1;
                if i >= args.len() {
                    eprintln!("missing path after --repo");
                    return 2;
                }
                repo = PathBuf::from(&args[i]);
            }
            other => {
                eprintln!("unknown flag for doctor: {other}");
                return 2;
            }
        }
        i += 1;
    }

    let mut failed = false;
    for (label, ok) in doctor_check(&repo) {
        println!("[{}] {}", if ok { "OK" } else { "MISSING" }, label);
        if !ok {
            failed = true;
        }
    }
    if failed { 1 } else { 0 }
}

fn main() {
    let args: Vec<String> = env::args().skip(1).collect();
    let Some(cmd) = args.first().map(String::as_str) else {
        usage();
        process::exit(2);
    };
    let code = match cmd {
        "cache" => cmd_cache(&args[1..]),
        "status" => cmd_status(&args[1..]),
        "log" => cmd_log(&args[1..]),
        "doctor" => cmd_doctor(&args[1..]),
        "-h" | "--help" | "help" => {
            usage();
            0
        }
        other => {
            eprintln!("unknown subcommand: {other}");
            usage();
            2
        }
    };
    process::exit(code);
}
