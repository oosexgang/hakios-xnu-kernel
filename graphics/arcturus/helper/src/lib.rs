use std::collections::BTreeMap;
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};

/// Magic header for serialized graphics stage cache files (compiler.cpp: kCacheMagic = "HMCS").
pub const MAGIC_STAGE: u32 = 0x5343_4d48;
/// Magic header for serialized compute kernel cache files (compiler.cpp: kKernelCacheMagic = "HMCK").
pub const MAGIC_KERNEL: u32 = 0x4b43_4d48;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CacheEntryKind {
    Stage,
    Kernel,
    FoldMask,
    Unknown,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CacheEntry {
    pub path: PathBuf,
    pub generation: String,
    pub kind: CacheEntryKind,
    pub bytes: u64,
    pub magic_ok: bool,
}

#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct CacheSummary {
    pub dir: PathBuf,
    pub stage_count: usize,
    pub kernel_count: usize,
    pub fold_count: usize,
    pub other_count: usize,
    pub invalid_magic_count: usize,
    pub total_bytes: u64,
    pub by_generation: BTreeMap<String, usize>,
    pub entries: Vec<CacheEntry>,
}

/// Classify a cache file name into its generation prefix and Arcturus cache entry kind.
pub fn classify_cache_filename(name: &str) -> Option<(String, CacheEntryKind)> {
    let dash = name.find('-')?;
    if dash != 8 || !name[..dash].bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    let gen = name[..dash].to_ascii_lowercase();
    let rest = &name[dash + 1..];
    let kind = if rest.starts_with("fold-") && rest.ends_with(".stage") {
        CacheEntryKind::FoldMask
    } else if rest.ends_with(".stage") {
        CacheEntryKind::Stage
    } else if rest.ends_with(".kernel") {
        CacheEntryKind::Kernel
    } else {
        CacheEntryKind::Unknown
    };
    Some((gen, kind))
}

fn read_le_u32(path: &Path) -> Option<u32> {
    let mut f = fs::File::open(path).ok()?;
    let mut buf = [0u8; 4];
    f.read_exact(&mut buf).ok()?;
    Some(u32::from_le_bytes(buf))
}

/// Inspect a cache or seed directory containing `.stage`, `.kernel`, and `-fold-*.stage` files.
pub fn inspect_cache_dir(dir: &Path) -> Result<CacheSummary, String> {
    let rd = fs::read_dir(dir)
        .map_err(|e| format!("failed to read cache directory {}: {e}", dir.display()))?;
    let mut summary = CacheSummary {
        dir: dir.to_path_buf(),
        ..Default::default()
    };

    for item in rd {
        let entry = item.map_err(|e| format!("directory entry error: {e}"))?;
        let path = entry.path();
        if !path.is_file() {
            continue;
        }
        let Some(name) = path.file_name().and_then(|s| s.to_str()) else {
            continue;
        };
        let meta = entry
            .metadata()
            .map_err(|e| format!("metadata error for {}: {e}", path.display()))?;
        let bytes = meta.len();
        let (generation, kind) =
            classify_cache_filename(name).unwrap_or_else(|| ("legacy".to_string(), CacheEntryKind::Unknown));

        let magic_ok = match kind {
            CacheEntryKind::Stage => read_le_u32(&path) == Some(MAGIC_STAGE),
            CacheEntryKind::Kernel => read_le_u32(&path) == Some(MAGIC_KERNEL),
            CacheEntryKind::FoldMask => bytes > 0 && bytes <= 256,
            CacheEntryKind::Unknown => true,
        };

        match kind {
            CacheEntryKind::Stage => summary.stage_count += 1,
            CacheEntryKind::Kernel => summary.kernel_count += 1,
            CacheEntryKind::FoldMask => summary.fold_count += 1,
            CacheEntryKind::Unknown => summary.other_count += 1,
        }
        if !magic_ok {
            summary.invalid_magic_count += 1;
        }
        summary.total_bytes += bytes;
        *summary.by_generation.entry(generation.clone()).or_insert(0) += 1;
        summary.entries.push(CacheEntry {
            path,
            generation,
            kind,
            bytes,
            magic_ok,
        });
    }

    summary.entries.sort_by(|a, b| a.path.cmp(&b.path));
    Ok(summary)
}

/// Prune `.stage` and `.kernel` cache entries not matching `keep_generation` (or keep the generation with the most files).
pub fn prune_stale_generations(dir: &Path, keep_generation: Option<&str>) -> Result<(String, usize), String> {
    let summary = inspect_cache_dir(dir)?;
    let target = match keep_generation {
        Some(g) => g.to_ascii_lowercase(),
        None => summary
            .by_generation
            .iter()
            .filter(|(g, _)| g.as_str() != "legacy")
            .max_by_key(|(_, count)| *count)
            .map(|(g, _)| g.clone())
            .ok_or_else(|| "no valid generation found to retain".to_string())?,
    };

    let mut removed = 0usize;
    for entry in &summary.entries {
        if matches!(
            entry.kind,
            CacheEntryKind::Stage | CacheEntryKind::Kernel | CacheEntryKind::FoldMask
        ) && entry.generation != target
            && fs::remove_file(&entry.path).is_ok()
        {
            removed += 1;
        }
    }
    Ok((target, removed))
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WarmupStatus {
    pub done: u32,
    pub total: u32,
    pub running: bool,
    pub folds: u32,
    pub label: String,
}

impl WarmupStatus {
    /// Parse `/private/var/tmp/arcturus_warmup.status` (`done/total/running/folds/label`).
    pub fn parse(raw: &str) -> Result<Self, String> {
        let line = raw.trim();
        let parts: Vec<&str> = line.splitn(5, '/').collect();
        if parts.len() < 4 {
            return Err(format!("invalid warmup status line: {line:?}"));
        }
        let done = parts[0]
            .parse::<u32>()
            .map_err(|e| format!("invalid done count: {e}"))?;
        let total = parts[1]
            .parse::<u32>()
            .map_err(|e| format!("invalid total count: {e}"))?;
        let running = parts[2]
            .parse::<i32>()
            .map_err(|e| format!("invalid running flag: {e}"))?
            != 0;
        let folds = parts[3]
            .parse::<u32>()
            .map_err(|e| format!("invalid fold count: {e}"))?;
        let label = parts.get(4).copied().unwrap_or("arcturus").to_string();
        Ok(Self {
            done,
            total,
            running,
            folds,
            label,
        })
    }

    pub fn percent(&self) -> f64 {
        if self.total == 0 {
            return 0.0;
        }
        (self.done as f64 * 100.0) / (self.total as f64)
    }
}

#[derive(Debug, Default, Clone, PartialEq)]
pub struct LogMetrics {
    pub hud_attached: bool,
    pub start_tapped: bool,
    pub preloaded_stages: Option<(u32, u32)>,
    pub fps_windows: usize,
    pub fps_min: Option<f64>,
    pub fps_max: Option<f64>,
    pub max_frame_spike_ms: u32,
    pub frames_over_20ms: u64,
    pub frames_over_34ms: u64,
    pub peak_temp_c: Option<f64>,
    pub thermal_throttles: usize,
    pub peak_trapped_timers_per_sec: u64,
    pub mad_crashes: usize,
    pub kernel_compiles: usize,
}

fn parse_first_f64_before(s: &str, suffix: &str) -> Option<f64> {
    let idx = s.find(suffix)?;
    let prefix = s[..idx].trim_end();
    let token = prefix.split_whitespace().last()?;
    token.parse::<f64>().ok()
}

fn parse_u32_after(s: &str, prefix: &str) -> Option<u32> {
    let idx = s.find(prefix)?;
    let rest = s[idx + prefix.len()..].trim_start();
    let token = rest.split(|c: char| !c.is_ascii_digit()).next()?;
    token.parse::<u32>().ok()
}

fn parse_u64_before(s: &str, suffix: &str) -> Option<u64> {
    let idx = s.find(suffix)?;
    let prefix = s[..idx].trim_end();
    let token = prefix.split_whitespace().last()?;
    token.parse::<u64>().ok()
}

/// Extract Arcturus HUD, FPS, thermal, timer-trap, and shader-compile metrics from a live run log.
pub fn analyze_log_str(contents: &str) -> LogMetrics {
    let mut m = LogMetrics::default();

    for line in contents.lines() {
        if line.contains("arcturus-hud: attached") {
            m.hud_attached = true;
        } else if line.contains("arcturus-hud: Start tapped by user") {
            m.start_tapped = true;
        } else if line.contains("cache warmup: preloaded ") {
            if let Some(stages) = line
                .split("preloaded ")
                .nth(1)
                .and_then(|r| r.split_whitespace().next())
                .and_then(|v| v.parse::<u32>().ok())
            {
                let folds = line
                    .split('(')
                    .nth(1)
                    .and_then(|r| r.split_whitespace().next())
                    .and_then(|v| v.parse::<u32>().ok())
                    .unwrap_or(0);
                m.preloaded_stages = Some((stages, folds));
            }
        } else if line.starts_with("fps: ") {
            if let Some(fps) = parse_first_f64_before(line, " a second while moving") {
                m.fps_windows += 1;
                m.fps_min = Some(m.fps_min.map_or(fps, |cur| cur.min(fps)));
                m.fps_max = Some(m.fps_max.map_or(fps, |cur| cur.max(fps)));
            }
            if let Some(spike) = parse_u32_after(line, "longest ") {
                m.max_frame_spike_ms = m.max_frame_spike_ms.max(spike);
            }
            if let Some(over20) = parse_u64_before(line, " over 20 ms") {
                m.frames_over_20ms += over20;
            }
            if let Some(over34) = parse_u64_before(line, " over 34") {
                m.frames_over_34ms += over34;
            }
        } else if line.contains("MiniIOMobileFramebuffer: from one frame to the next:") {
            if let Some(spike) = parse_u32_after(line, "(the longest ") {
                m.max_frame_spike_ms = m.max_frame_spike_ms.max(spike);
            }
        } else if line.starts_with("thermal:") {
            if let Some(temp) = parse_first_f64_before(line, " C") {
                m.peak_temp_c = Some(m.peak_temp_c.map_or(temp, |cur| cur.max(temp)));
            }
            if line.contains("held back ") && !line.contains("held back 0 of ") {
                m.thermal_throttles += 1;
            }
        } else if line.contains("timer reads trapped: ") {
            if let Some(rate) = line
                .split("timer reads trapped: ")
                .nth(1)
                .and_then(|r| r.split('/').next())
                .and_then(|v| v.parse::<u64>().ok())
            {
                m.peak_trapped_timers_per_sec = m.peak_trapped_timers_per_sec.max(rate);
            }
        } else if line.contains("darwin: crash mobileactivation") {
            m.mad_crashes += 1;
        } else if line.contains("ArcturusEngine[") && line.contains(": compiled ") {
            m.kernel_compiles += 1;
        }
    }

    m
}

/// Verify that expected Arcturus Engine files exist under `repo_root`.
pub fn doctor_check(repo_root: &Path) -> Vec<(&'static str, bool)> {
    let checks = [
        ("graphics/arcturus/Makefile", "graphics/arcturus/Makefile"),
        ("graphics/arcturus/assets/banner.jpg", "graphics/arcturus/assets/banner.jpg"),
        ("graphics/arcturus/runtime/ArcturusEngine.plist", "graphics/arcturus/runtime/ArcturusEngine.plist"),
        ("graphics/arcturus/runtime/plugin/plugin.h", "graphics/arcturus/runtime/plugin/plugin.h"),
        ("graphics/arcturus/src/compiler.cpp", "graphics/arcturus/src/compiler.cpp"),
        ("userland/darwin/userland/arcturus.sh", "userland/darwin/userland/arcturus.sh"),
        ("userland/darwin/userland/inject_shader_hud.m", "userland/darwin/userland/inject_shader_hud.m"),
    ];
    checks
        .into_iter()
        .map(|(label, rel)| (label, repo_root.join(rel).exists()))
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn temp_dir(tag: &str) -> PathBuf {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("arcturus-helper-test-{tag}-{nanos}"));
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn classifies_cache_filenames() {
        assert_eq!(
            classify_cache_filename("a1b2c3d4-0123456789abcdef0123456789abcdef.stage"),
            Some(("a1b2c3d4".to_string(), CacheEntryKind::Stage))
        );
        assert_eq!(
            classify_cache_filename("a1b2c3d4-0123456789abcdef0123456789abcdef.kernel"),
            Some(("a1b2c3d4".to_string(), CacheEntryKind::Kernel))
        );
        assert_eq!(
            classify_cache_filename("a1b2c3d4-fold-0011223344556677.stage"),
            Some(("a1b2c3d4".to_string(), CacheEntryKind::FoldMask))
        );
        assert_eq!(classify_cache_filename("notes.txt"), None);
    }

    #[test]
    fn inspects_and_prunes_cache_files() {
        let dir = temp_dir("cache");
        let keep_stage = dir.join("11112222-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.stage");
        let keep_kernel = dir.join("11112222-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb.kernel");
        let keep_fold = dir.join("11112222-fold-0123456789abcdef.stage");
        let old_stage = dir.join("deadbeef-cccccccccccccccccccccccccccccccc.stage");

        fs::write(&keep_stage, MAGIC_STAGE.to_le_bytes()).unwrap();
        fs::write(&keep_kernel, MAGIC_KERNEL.to_le_bytes()).unwrap();
        fs::write(&keep_fold, [1u8; 52]).unwrap();
        fs::write(&old_stage, MAGIC_STAGE.to_le_bytes()).unwrap();

        let summary = inspect_cache_dir(&dir).unwrap();
        assert_eq!(summary.stage_count, 2);
        assert_eq!(summary.kernel_count, 1);
        assert_eq!(summary.fold_count, 1);
        assert_eq!(summary.invalid_magic_count, 0);

        let (kept, removed) = prune_stale_generations(&dir, Some("11112222")).unwrap();
        assert_eq!(kept, "11112222");
        assert_eq!(removed, 1);
        assert!(!old_stage.exists());
        assert!(keep_stage.exists() && keep_kernel.exists() && keep_fold.exists());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn parses_warmup_status_and_log_metrics() {
        let status = WarmupStatus::parse("320/637/1/7/ir3_89ab\n").unwrap();
        assert_eq!(status.done, 320);
        assert_eq!(status.total, 637);
        assert!(status.running);
        assert_eq!(status.folds, 7);
        assert_eq!(status.label, "ir3_89ab");
        assert!(status.percent() > 50.0);

        let sample_log = "\
darwin: arcturus-hud: attached iOS 27 dialog to SBCoverSheetWindow (lvl=1050)\n\
darwin: arcturus-hud: Start tapped by user\n\
ArcturusEngine[backboardd 36]: cache warmup: preloaded 637 stages (7 folds) into memory\n\
ArcturusEngine[iconservicesagent 80]: compiled ci_clampRect: 4 resources\n\
fps: 556.495: 119 frames, 118.2 a second while moving (119 in 1006 ms), longest 15 ms, 0 over 20 ms, 0 over 34\n\
fps: 545.713: 48 frames, 72.0 a second while moving (43 in 597 ms), longest 66 ms, 5 over 20 ms, 4 over 34\n\
thermal: 80.2 C: held back 4 of 7 (rows 4 5 5)\n\
tl: k 1114 looks (0 while the interface moved), 9 times the small cores taken, 10 times parked again, parked now;; timer reads trapped: 25982/s\n\
darwin: crash mobileactivation[397] signal 6\n";

        let metrics = analyze_log_str(sample_log);
        assert!(metrics.hud_attached);
        assert!(metrics.start_tapped);
        assert_eq!(metrics.preloaded_stages, Some((637, 7)));
        assert_eq!(metrics.fps_windows, 2);
        assert_eq!(metrics.fps_min, Some(72.0));
        assert_eq!(metrics.fps_max, Some(118.2));
        assert_eq!(metrics.max_frame_spike_ms, 66);
        assert_eq!(metrics.frames_over_20ms, 5);
        assert_eq!(metrics.frames_over_34ms, 4);
        assert_eq!(metrics.peak_temp_c, Some(80.2));
        assert_eq!(metrics.thermal_throttles, 1);
        assert_eq!(metrics.peak_trapped_timers_per_sec, 25982);
        assert_eq!(metrics.mad_crashes, 1);
        assert_eq!(metrics.kernel_compiles, 1);
    }
}
