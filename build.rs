use std::path::PathBuf;

fn main() {
    let manifest_dir = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
    let cfg_header = manifest_dir.join("src/matte_sb_config.h");

    println!("cargo:rerun-if-changed=src/matte_cobalt_bridge.h");
    println!("cargo:rerun-if-changed=src/matte_sb_config.h");
    println!("cargo:rerun-if-changed=src/matte_starboard.cpp");
    println!("cargo:rerun-if-changed=src/sb_player.cpp");
    println!("cargo:rerun-if-changed=src/sb_punch_out.cpp");
    println!("cargo:rerun-if-env-changed=MATTE_COBALT_PLAYER");
    // Prototype (poc/punch-out): Matte's player plays the video; the old
    // player (FFmpeg on the CPU, into textures) stays a build away.
    let player = match std::env::var("MATTE_COBALT_PLAYER").as_deref() {
        Ok("texture") => "src/sb_player.cpp",
        _ => "src/sb_punch_out.cpp",
    };

    let mut build = cc::Build::new();
    build
        .cpp(true)
        .std("c++17")
        .define("STARBOARD", None)
        .define(
            "STARBOARD_CONFIGURATION_INCLUDE",
            Some(format!("\"{}\"", cfg_header.display()).as_str()),
        )
        .include("starboard-ref")
        .include("src")
        .file("src/matte_starboard.cpp")
        .file(player)
        .file("starboard-ref/starboard/shared/gles/system_gles3.cc")
        .flag_if_supported("-Wno-unused-parameter")
        .flag_if_supported("-Wno-deprecated-declarations")
        .flag_if_supported("-Wno-expansion-to-defined")
        .cargo_metadata(false);

    let texture = player == "src/sb_player.cpp";
    let matte_inc = std::env::var("MATTE_FFMPEG_INC").ok().filter(|s| !s.is_empty());
    let matte_lib = std::env::var("MATTE_FFMPEG_LIB").ok().filter(|s| !s.is_empty());
    if !texture {
        // Punch-out decodes nothing: no FFmpeg.
    } else if let Some(ref inc) = matte_inc {
        build.include(inc);
    } else {
        for pkg in ["libavcodec", "libavutil"] {
            let lib = pkg_config::Config::new()
                .cargo_metadata(false)
                .probe(pkg)
                .unwrap_or_else(|e| panic!("failed to probe {pkg}: {e}"));
            for inc in lib.include_paths {
                build.include(inc);
            }
        }
    }

    build.compile("matte_starboard");

    // Export all Sb* and kSb* symbols from the main binary so dlopen("libcobalt.so")
    // resolves them cleanly (prevent --gc-sections from stripping Starboard symbols).
    println!("cargo:rustc-link-search=native={}", std::env::var("OUT_DIR").unwrap());
    println!("cargo:rustc-link-lib=static:+whole-archive=matte_starboard");
    println!("cargo:rustc-link-lib=dylib=stdc++");
    println!("cargo:rustc-link-arg=-Wl,--export-dynamic");
    println!("cargo:rustc-link-arg=-Wl,--no-gc-sections");
    println!("cargo:rustc-link-arg=-Wl,-rpath,/lib:/run/matte/gpu/lib");

    if !texture {
    } else if let Some(ref libdir) = matte_lib {
        println!("cargo:rustc-link-search=native={libdir}");
        println!("cargo:rustc-link-arg=-Wl,--allow-shlib-undefined");
        println!("cargo:rustc-link-lib=dylib=avcodec");
        println!("cargo:rustc-link-lib=dylib=avutil");
    } else {
        for pkg in ["libavcodec", "libavutil"] {
            pkg_config::Config::new()
                .probe(pkg)
                .unwrap_or_else(|e| panic!("failed to link {pkg}: {e}"));
        }
    }
    println!("cargo:rustc-link-lib=EGL");
    println!("cargo:rustc-link-lib=GLESv2");
    println!("cargo:rustc-link-lib=dl");
    println!("cargo:rustc-link-lib=pthread");
}
