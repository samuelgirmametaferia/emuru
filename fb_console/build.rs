use fontdue::{Font, FontSettings};
use std::{env, fs, path::PathBuf};

fn main() {
    let sources = [
        PathBuf::from("../data/fonts/SpaceMono-Regular.ttf"),
        PathBuf::from("../data/fonts/SpaceMono-Bold.ttf"),
        PathBuf::from("../data/fonts/SpaceMono-Italic.ttf"),
    ];
    let mut faces = Vec::new();
    let mut coverage_faces = Vec::new();
    for source in &sources {
        println!("cargo:rerun-if-changed={}", source.display());
        let bytes = fs::read(source).expect("read packaged Space Mono font");
        let font = Font::from_bytes(bytes, FontSettings::default()).expect("parse Space Mono");
        let mut glyphs = [[0u16; 32]; 256];
        let mut coverage_glyphs = [[0u32; 32]; 256];
        for code in 32u8..=126 {
            // A native 16x32 atlas avoids scaling an 8x16 bitmap into visible
            // 2x2 blocks at 1080p. Space Mono is rasterized close to its
            // natural screen size, with a common baseline across all faces.
            let (metrics, bitmap) = font.rasterize(code as char, 26.0);
            let left = (16isize - metrics.width as isize) / 2 + metrics.xmin as isize;
            let top = 25isize - metrics.height as isize - metrics.ymin as isize;
            for source_y in 0..metrics.height {
                let destination_y = top + source_y as isize;
                if !(0..32).contains(&destination_y) {
                    continue;
                }
                for source_x in 0..metrics.width {
                    let destination_x = left + source_x as isize;
                    if (0..16).contains(&destination_x) {
                        let alpha = bitmap[source_y * metrics.width + source_x];
                        let coverage = ((alpha as u16 + 42) / 85).min(3) as u32;
                        if coverage != 0 {
                            let shift = (15 - destination_x as u32) * 2;
                            coverage_glyphs[code as usize][destination_y as usize] |=
                                coverage << shift;
                        }
                        if coverage >= 2 {
                            glyphs[code as usize][destination_y as usize] |=
                                0x8000 >> destination_x as u8;
                        }
                    }
                }
            }
        }
        faces.push(glyphs);
        coverage_faces.push(coverage_glyphs);
    }
    let mut output = String::from(
        "pub const TERMINAL_FONT_WIDTH: usize = 16;\n\
         pub const TERMINAL_FONT_HEIGHT: usize = 32;\n\
         pub const FONT_FACES: [[[u16; 32]; 256]; 3] = [\n",
    );
    for face in faces {
        output.push_str("  [\n");
        for glyph in face {
            output.push_str("    [");
            for (index, byte) in glyph.iter().enumerate() {
                if index != 0 {
                    output.push_str(", ");
                }
                output.push_str(&format!("0x{byte:04x}"));
            }
            output.push_str("],\n");
        }
        output.push_str("  ],\n");
    }
    output.push_str("];\n");
    output.push_str("pub const FONT_COVERAGE: [[[u32; 32]; 256]; 3] = [\n");
    for face in coverage_faces {
        output.push_str("  [\n");
        for glyph in face {
            output.push_str("    [");
            for (index, row) in glyph.iter().enumerate() {
                if index != 0 {
                    output.push_str(", ");
                }
                output.push_str(&format!("0x{row:08x}"));
            }
            output.push_str("],\n");
        }
        output.push_str("  ],\n");
    }
    output.push_str("];\n");
    let destination =
        PathBuf::from(env::var_os("OUT_DIR").expect("OUT_DIR")).join("terminal_fonts.rs");
    fs::write(destination, output).expect("write generated Space Mono atlases");
}
