//! Built-in Rayleigh shader programs (TGSI text, executed by the host GPU via
//! VirGL). The same programs have bit-equivalent software implementations in
//! `soft.rs`, which is why they are a fixed, documented set.

/// 2D vertex: pos.xy (pixels), uv.xy, color (RGBA8 unorm), params.xyzw.
/// CONST[0] = (2/w, 2/h, -1, -1) maps pixels to clip space; set by the kernel.
pub const VS_2D: &str = "VERT
DCL IN[0]
DCL IN[1]
DCL IN[2]
DCL IN[3]
DCL OUT[0], POSITION
DCL OUT[1], GENERIC[0]
DCL OUT[2], GENERIC[1]
DCL OUT[3], GENERIC[2]
DCL CONST[0]
DCL TEMP[0]
IMM[0] FLT32 {    0.0000,     1.0000,     0.0000,     0.0000}
  0: MAD TEMP[0].xy, IN[0].xyyy, CONST[0].xyyy, CONST[0].zwww
  1: MOV TEMP[0].z, IMM[0].xxxx
  2: MOV TEMP[0].w, IMM[0].yyyy
  3: MOV OUT[0], TEMP[0]
  4: MOV OUT[1], IN[1]
  5: MOV OUT[2], IN[2]
  6: MOV OUT[3], IN[3]
  7: END
";

/// Flat vertex color.
pub const FS_COLOR: &str = "FRAG
DCL IN[0], GENERIC[0], PERSPECTIVE
DCL IN[1], GENERIC[1], PERSPECTIVE
DCL OUT[0], COLOR
  0: MOV OUT[0], IN[1]
  1: END
";

/// texture(uv) * color.
pub const FS_TEXTURE: &str = "FRAG
DCL IN[0], GENERIC[0], PERSPECTIVE
DCL IN[1], GENERIC[1], PERSPECTIVE
DCL OUT[0], COLOR
DCL SAMP[0]
DCL SVIEW[0], 2D, FLOAT
DCL TEMP[0]
  0: TEX TEMP[0], IN[0], SAMP[0], 2D
  1: MUL OUT[0], TEMP[0], IN[1]
  2: END
";

/// Glyph/coverage mask: rgb = color.rgb, a = color.a * texture(uv).r.
pub const FS_MASK: &str = "FRAG
DCL IN[0], GENERIC[0], PERSPECTIVE
DCL IN[1], GENERIC[1], PERSPECTIVE
DCL OUT[0], COLOR
DCL SAMP[0]
DCL SVIEW[0], 2D, FLOAT
DCL TEMP[0]
  0: TEX TEMP[0], IN[0], SAMP[0], 2D
  1: MOV OUT[0].xyz, IN[1].xyzz
  2: MUL OUT[0].w, IN[1].wwww, TEMP[0].xxxx
  3: END
";

/// Signed-distance rounded rectangle with soft edge (UI panels, shadows).
/// uv = local position relative to the rectangle centre (pixels);
/// params = (half_width, half_height, corner_radius, edge_softness).
pub const FS_SDF: &str = "FRAG
DCL IN[0], GENERIC[0], PERSPECTIVE
DCL IN[1], GENERIC[1], PERSPECTIVE
DCL IN[2], GENERIC[2], PERSPECTIVE
DCL OUT[0], COLOR
DCL TEMP[0..2]
IMM[0] FLT32 {    0.0000,     0.5000,     1.0000,     0.0000}
  0: ABS TEMP[0].xy, IN[0].xyyy
  1: ADD TEMP[1].xy, IN[2].xyyy, -IN[2].zzzz
  2: ADD TEMP[0].xy, TEMP[0].xyyy, -TEMP[1].xyyy
  3: MAX TEMP[1].xy, TEMP[0].xyyy, IMM[0].xxxx
  4: DP2 TEMP[1].x, TEMP[1].xyyy, TEMP[1].xyyy
  5: SQRT TEMP[1].x, TEMP[1].xxxx
  6: MAX TEMP[2].x, TEMP[0].xxxx, TEMP[0].yyyy
  7: MIN TEMP[2].x, TEMP[2].xxxx, IMM[0].xxxx
  8: ADD TEMP[1].x, TEMP[1].xxxx, TEMP[2].xxxx
  9: ADD TEMP[1].x, TEMP[1].xxxx, -IN[2].zzzz
 10: RCP TEMP[2].x, IN[2].wwww
 11: MAD TEMP[1].x, -TEMP[1].xxxx, TEMP[2].xxxx, IMM[0].yyyy
 12: MOV_SAT TEMP[1].x, TEMP[1].xxxx
 13: MOV OUT[0].xyz, IN[1].xyzz
 14: MUL OUT[0].w, IN[1].wwww, TEMP[1].xxxx
 15: END
";

/// 3D mesh vertex: pos.xyz, normal.xyz, color (RGBA8 unorm).
/// CONST[0..3] = model-view-projection rows, CONST[4..6] = model rows.
pub const VS_MESH: &str = "VERT
DCL IN[0]
DCL IN[1]
DCL IN[2]
DCL OUT[0], POSITION
DCL OUT[1], GENERIC[0]
DCL OUT[2], GENERIC[1]
DCL OUT[3], GENERIC[2]
DCL CONST[0..6]
DCL TEMP[0..1]
IMM[0] FLT32 {    0.0000,     1.0000,     0.0000,     0.0000}
  0: MOV TEMP[1].xyz, IN[0].xyzz
  1: MOV TEMP[1].w, IMM[0].yyyy
  2: DP4 TEMP[0].x, CONST[0], TEMP[1]
  3: DP4 TEMP[0].y, CONST[1], TEMP[1]
  4: DP4 TEMP[0].z, CONST[2], TEMP[1]
  5: DP4 TEMP[0].w, CONST[3], TEMP[1]
  6: MOV OUT[0], TEMP[0]
  7: DP3 TEMP[0].x, CONST[4].xyzz, IN[1].xyzz
  8: DP3 TEMP[0].y, CONST[5].xyzz, IN[1].xyzz
  9: DP3 TEMP[0].z, CONST[6].xyzz, IN[1].xyzz
 10: MOV TEMP[0].w, IMM[0].xxxx
 11: MOV OUT[1], TEMP[0]
 12: MOV OUT[2], IN[2]
 13: DP4 TEMP[0].x, CONST[4], TEMP[1]
 14: DP4 TEMP[0].y, CONST[5], TEMP[1]
 15: DP4 TEMP[0].z, CONST[6], TEMP[1]
 16: MOV TEMP[0].w, IMM[0].yyyy
 17: MOV OUT[3], TEMP[0]
 18: END
";

/// Lit surface: ambient + key light (diffuse + Blinn-Phong specular) + fill
/// light + rim light. Fragment constants:
///  CONST[0] key light direction (towards light)   CONST[1] key light colour
///  CONST[2] fill light direction                  CONST[3] fill light colour
///  CONST[4] camera position                       CONST[5] ambient colour
///  CONST[6] (specular, shininess, rim strength, rim power)
///  CONST[7] rim colour
pub const FS_LIT: &str = "FRAG
DCL IN[0], GENERIC[0], PERSPECTIVE
DCL IN[1], GENERIC[1], PERSPECTIVE
DCL IN[2], GENERIC[2], PERSPECTIVE
DCL OUT[0], COLOR
DCL CONST[0..7]
DCL TEMP[0..5]
IMM[0] FLT32 {    0.0000,     1.0000,     0.5000,     2.0000}
  0: DP3 TEMP[0].x, IN[0].xyzz, IN[0].xyzz
  1: RSQ TEMP[0].x, TEMP[0].xxxx
  2: MUL TEMP[0].xyz, IN[0].xyzz, TEMP[0].xxxx
  3: ADD TEMP[1].xyz, CONST[4].xyzz, -IN[2].xyzz
  4: DP3 TEMP[1].w, TEMP[1].xyzz, TEMP[1].xyzz
  5: RSQ TEMP[1].w, TEMP[1].wwww
  6: MUL TEMP[1].xyz, TEMP[1].xyzz, TEMP[1].wwww
  7: DP3 TEMP[2].x, TEMP[0].xyzz, CONST[0].xyzz
  8: MAX TEMP[2].x, TEMP[2].xxxx, IMM[0].xxxx
  9: ADD TEMP[3].xyz, CONST[0].xyzz, TEMP[1].xyzz
 10: DP3 TEMP[3].w, TEMP[3].xyzz, TEMP[3].xyzz
 11: RSQ TEMP[3].w, TEMP[3].wwww
 12: MUL TEMP[3].xyz, TEMP[3].xyzz, TEMP[3].wwww
 13: DP3 TEMP[2].y, TEMP[0].xyzz, TEMP[3].xyzz
 14: MAX TEMP[2].y, TEMP[2].yyyy, IMM[0].xxxx
 15: POW TEMP[2].y, TEMP[2].yyyy, CONST[6].yyyy
 16: MUL TEMP[2].y, TEMP[2].yyyy, CONST[6].xxxx
 17: MUL TEMP[4].xyz, CONST[5].xyzz, IN[1].xyzz
 18: MUL TEMP[5].xyz, CONST[1].xyzz, TEMP[2].xxxx
 19: MAD TEMP[4].xyz, TEMP[5].xyzz, IN[1].xyzz, TEMP[4].xyzz
 20: MAD TEMP[4].xyz, CONST[1].xyzz, TEMP[2].yyyy, TEMP[4].xyzz
 21: DP3 TEMP[2].z, TEMP[0].xyzz, CONST[2].xyzz
 22: MAX TEMP[2].z, TEMP[2].zzzz, IMM[0].xxxx
 23: MUL TEMP[5].xyz, CONST[3].xyzz, TEMP[2].zzzz
 24: MAD TEMP[4].xyz, TEMP[5].xyzz, IN[1].xyzz, TEMP[4].xyzz
 25: DP3 TEMP[2].w, TEMP[0].xyzz, TEMP[1].xyzz
 26: MAX TEMP[2].w, TEMP[2].wwww, IMM[0].xxxx
 27: ADD TEMP[2].w, IMM[0].yyyy, -TEMP[2].wwww
 28: POW TEMP[2].w, TEMP[2].wwww, CONST[6].wwww
 29: MUL TEMP[2].w, TEMP[2].wwww, CONST[6].zzzz
 30: MAD TEMP[4].xyz, CONST[7].xyzz, TEMP[2].wwww, TEMP[4].xyzz
 31: MOV OUT[0].xyz, TEMP[4].xyzz
 32: MOV OUT[0].w, IN[1].wwww
 33: END
";

/// Signed-distance-field text. The atlas stores 0.5 on the outline and rises
/// towards 1.0 inside. params.x = edge sharpness (1 / SDF width of one screen
/// pixel), params.y = bias added to the distance (weight / gamma tweak).
pub const FS_SDF_TEXT: &str = "FRAG
DCL IN[0], GENERIC[0], PERSPECTIVE
DCL IN[1], GENERIC[1], PERSPECTIVE
DCL IN[2], GENERIC[2], PERSPECTIVE
DCL OUT[0], COLOR
DCL SAMP[0]
DCL SVIEW[0], 2D, FLOAT
DCL TEMP[0..1]
IMM[0] FLT32 {    0.5000,     0.0000,     1.0000,     0.0000}
  0: TEX TEMP[0], IN[0], SAMP[0], 2D
  1: ADD TEMP[1].x, TEMP[0].xxxx, -IMM[0].xxxx
  2: ADD TEMP[1].x, TEMP[1].xxxx, IN[2].yyyy
  3: MAD_SAT TEMP[1].x, TEMP[1].xxxx, IN[2].xxxx, IMM[0].xxxx
  4: MOV OUT[0].xyz, IN[1].xyzz
  5: MUL OUT[0].w, IN[1].wwww, TEMP[1].xxxx
  6: END
";
