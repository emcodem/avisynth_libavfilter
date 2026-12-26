# LavfiScope: picture, luma waveform, vectorscope, audio meters and Lissajous on one 1480x920 screen.
# The layout follows FranceBB's VideoTek (https://github.com/FranceBB/VideoTek); the scopes are FFmpeg filters
# (libplacebo, showvolume, avectorscope, drawtext, ...), run by avslavfi.
#
#   LavfiScope()                               volts scale; SDR, HLG or PQ from _Transfer, else SDR
#   LavfiScope(mode="PQ", type="nits")         mode: SDR, HLG, PQ     type: volts, nits
#
#   detailed    PQ nits: a line every 1000 nits
#   targets     vectorscope: boxes of the 75% colour bars
#   wave, vect  brightness of waveform and vectorscope, 1 is normal
#   zoom        Lissajous: 1: full scale at the border; 2: -6 dB at the border
#   matrix      "601", "709" or "2020": instead of what the clip says
#   gpu         true: waveform, vectorscope and the numbers are counted by a Vulkan shader (LS_Shader), run by libplacebo;
#               false: the FFmpeg filters waveform, vectorscope and signalstats on the CPU. Both count every pixel.
#   font        a font file, with / and without the drive's backslash
#   threads     of the Prefetch at the end of the scope, 4; 0: none, for scripts with a Prefetch of their own behind it
#               (two of them are slower than one)
#
# _Matrix and _ColorRange of the clip count. Without them: limited range; 601 up to 576 lines, 2020 for UHD with 10 bit
# or more, else 709.

# compiled shaders, for fast jumps: small files LavfiScope_cache* next to this file
global LS_cache = ScriptDir() + "LavfiScope_cache_"

function LavfiScope(clip c, string "mode", string "type", bool "detailed", bool "targets", float "wave", float "vect", float "zoom", string "matrix", bool "gpu", string "font", int "threads")
{
    Assert(c.HasVideo, "LavfiScope: the clip has no picture")
    transfer = LS_Prop(c, "_Transfer", 2)
    mode     = UCase(Default(mode, transfer == 16 ? "PQ" : transfer == 18 ? "HLG" : "SDR"))
    type     = LCase(Default(type, "volts"))
    detailed = Default(detailed, false)
    targets  = Default(targets, true)
    gpu      = Default(gpu, true)
    threads  = Default(threads, 4)
    wave     = Default(wave, 1.0)
    vect     = Default(vect, 1.0)
    zoom     = Default(zoom, 1.0)
    matrix   = Default(matrix, "")
    Assert(matrix == "" || matrix == "601" || matrix == "709" || matrix == "2020", "LavfiScope: matrix must be 601, 709 or 2020")
    global LS_font = Default(font, "C:/Windows/Fonts/consola.ttf")
    Assert(mode == "SDR" || mode == "HLG" || mode == "PQ", "LavfiScope: mode must be SDR, HLG or PQ")
    Assert(type == "volts" || type == "nits", "LavfiScope: type must be volts or nits")

    # what the numbers of the clip mean
    m = matrix == "709" ? 1 : matrix == "601" ? 6 : matrix == "2020" ? 9 : LS_Prop(c, "_Matrix", 2)
    known = (m == 1 || m == 5 || m == 6 || m == 9 || m == 10) && !c.IsRGB
    m = known ? m : c.IsRGB ? 1 : c.Height <= 576 ? 6 : c.BitsPerComponent >= 10 && (c.Width >= 3840 || c.Height >= 2160) ? 9 : 1
    m = m == 5 ? 6 : m == 10 ? 9 : m
    r = LS_Prop(c, "_ColorRange", -1)
    full = r == 0 && !c.IsRGB
    mname = m == 1 ? "bt709" : m == 6 ? "smpte170m" : "bt2020nc"
    tag   = "setparams=range=tv:colorspace=bt709"     # the pictures of the scopes, as the screen
    yuv   = c.IsRGB ? "scale=out_color_matrix=bt709:out_range=tv"
        \           : "setparams=range=" + (full ? "pc" : "tv") + ":colorspace=" + mname

    b     = c.IsRGB ? Min(c.BitsPerComponent, 10) : c.BitsPerComponent
    # (named, as FFmpeg would change some formats to 8 bit here, e.g. gray)
    # (libplacebo crashes with 4:1:1, FFmpeg N-130772: every chroma value twice instead)
    yuv   = yuv + (gpu && c.IsYV411 ? ",scale=flags=neighbor" : "") + ",format=" + (c.IsRGB ? "yuv444p" : c.IsY || c.Is420 ? "yuv420p" : c.Is422 ? "yuv422p" : c.IsYV411 ? (gpu ? "yuv422p" : "yuv411p") : "yuv444p")
        \ + (b > 8 ? String(b) : "")

    # luma: value -> line of the 396 lines
    black = full ? 0. : 16.
    white = full ? 255. : 235.
    lines = type == "volts" ? LS_Volts(mode, black, white) : LS_Nits(mode, detailed, black, white)

    fps   = String(c.FrameRateNumerator) + "/" + String(c.FrameRateDenominator)
    nom   = String(Ceil(c.FrameRate - 0.01))
    f     = "round(t*" + fps + ")"
    part  = "\:d\:2}"
    tc    = "%{eif\:trunc(" + f + "/" + nom + "/3600)" + part + "\:%{eif\:mod(trunc(" + f + "/" + nom + "/60),60)" + part
        \ + "\:%{eif\:mod(trunc(" + f + "/" + nom + "),60)" + part + "\:%{eif\:mod(" + f + "," + nom + ")" + part
    info  = String(c.Width) + "x" + String(c.Height) + "  " + String(c.FrameRate, "%.3f") + " fps  " + c.PixelType + "  "
        \ + String(c.BitsPerComponent) + " bit  " + (c.IsRGB ? "RGB" : (m == 1 ? "Rec.709" : m == 6 ? "Rec.601" : "Rec.2020")
        \ + (known ? "" : " (assumed)") + (full ? "  full" : "  limited") + (r < 0 ? " (assumed)" : "")) + "  " + mode
    stat  = "%{metadata\:lavfi.signalstats."
    bits  = String(b) + " bit values"

    picture = "scale=w='trunc(min(704,396*dar)/2)*2':h='trunc(min(396,704/dar)/2)*2':out_color_matrix=bt709:out_range=tv,"
        \ + "setsar=1,format=yuv444p," + tag
    # GPU: the tag full range makes libplacebo give the shader the values as they are
    # Picture, counting and drawing are filters of their own: Prefetch runs them at the same time.
    small = gpu ? c.Lavfi(yuv + "," + picture, preroll=1) : c
    ready = c.IsPlanar && !c.IsRGB && !c.IsYUVA && !c.IsY && !c.IsYV411     # nothing to convert before the GPU
    count = gpu ? (ready ? c : c.Lavfi(yuv, preroll=1)).LavfiVk("setparams=range=pc:colorspace=" + mname + ",libplacebo=w=1480:h=920:format=yuv444p:range=tv:colorspace=bt709:dithering=none:peak_detect=0"
        \ + ":shader_cache='" + ReplaceStr(ReplaceStr(LS_cache, "\", "/"), ":", "\:") + "':custom_shader_bin=" + LS_Hex(LS_Shader(b, wave, vect)) + ",hwdownload,format=yuv444p,setsar=1," + tag, preroll=1) : c
    labels = gpu
        \ ? LS_Text("Y min", 6, 441, 13) + LS_Text("Y avg", 6, 461, 13) + LS_Text("Y max", 6, 481, 13)
        \ + LS_Text("U min", 6, 511, 13) + LS_Text("U max", 6, 531, 13) + LS_Text("V min", 6, 561, 13) + LS_Text("V max", 6, 581, 13)
        \ : LS_Text("Y min " + stat + "YMIN}", 8, 438, 13) + LS_Text("Y avg " + stat + "YAVG}", 8, 456, 13) + LS_Text("Y max " + stat + "YMAX}", 8, 474, 13)
        \ + LS_Text("U min " + stat + "UMIN}", 8, 498, 13) + LS_Text("U max " + stat + "UMAX}", 8, 516, 13)
        \ + LS_Text("V min " + stat + "VMIN}", 8, 540, 13) + LS_Text("V max " + stat + "VMAX}", 8, 558, 13)

    # CPU: numbers and picture, waveform, vectorscope. signalstats is the slowest: one graph for the even
    # frames and one for the odd ones. Its differences to the frame before are not used and would be wrong then
    nums  = yuv + ",signalstats," + picture + ",pad=1480:920:(704-iw)/2:(396-ih)/2:black" + labels
        \ + ",metadata=delete:lavfi.signalstats.YDIF,metadata=delete:lavfi.signalstats.UDIF,metadata=delete:lavfi.signalstats.VDIF"
    base  = gpu ? c : c.FrameCount < 2 ? c.Lavfi(nums, preroll=1) : Interleave(c.SelectEven().Lavfi(nums, preroll=1), c.SelectOdd().Lavfi(nums, preroll=1))
    waves = gpu ? c : c.Lavfi(yuv + ",format=yuv444p,waveform=mode=column:components=1:display=stack:intensity=" + String(Min(Max(35. / c.Height * wave, 0.004), 1))
        \ + ":tint0=-0.25:tint1=-0.25,scale=704:396,format=yuv444p," + tag, preroll=1)
    vects = gpu ? c : c.Lavfi(yuv + ",scale=flags=neighbor,format=yuv444p,vectorscope=mode=color3:intensity=" + String(Min(Max(12000. / c.Width / c.Height * vect, 0.004), 1))
        \ + ",scale=480:480:flags=neighbor,format=yuv444p," + tag, preroll=1)

    draw = (gpu ? "[0:v][1:v]overlay=(704-w)/2:(396-h)/2:format=yuv444"
        \         : "[2:v][0:v]overlay=710:0:format=yuv444[x];[x][1:v]overlay=112:418:format=yuv444")
        \ + lines
        \ + ",drawbox=112:418:480:480:white@0.35:1,drawbox=112:657:480:1:white@0.25:fill,drawbox=351:418:1:480:white@0.25:fill"
        \ + (targets ? LS_Targets(m, full) : "")
        \ + LS_Text(bits, 8, 418, 12, "gray")
        \ + (gpu ? labels : "")
        \ + LS_Text(info, 8, 901, 14) + LS_Text(tc, 1360, 899, 17)
        \ + (c.HasAudio ? "" : LS_Text("no audio", 1040, 640, 18, "gray"))
    v = gpu ? Lavfi(count, small, draw, preroll=1) : Lavfi(waves, vects, base, draw, preroll=1)
    v = c.HasAudio ? Lavfi(v, LS_Audio(c, fps, zoom), "[0:v][1:v]overlay=700:428:format=yuv444", preroll=1) : v
    return threads > 0 ? v.Prefetch(threads) : v
}

function LS_Audio(clip c, string fps, float zoom)
{
    n     = c.AudioChannels
    lane  = Max(Int(270 / n), 8)                      # width of a channel with its gap
    wide  = lane * n
    # showvolume's logarithmic scale: 1 + 0.21 * log10(level) of the height
    marks = LS_dB(0) + LS_dB(-9) + LS_dB(-18) + LS_dB(-30) + LS_dB(-40) + LS_dB(-60)
    return c.Lavfi("[0:a]asplit[a][b];"
        \ + "[a]showvolume=r=" + fps + ":o=v:w=440:h=" + String(lane - 4) + ":b=4:f=0.5:dm=1:t=0:v=0:ds=log,format=yuv444p,setparams=range=tv:colorspace=bt709[vol];"
        \ + "[b]pan=stereo|c0=c0|c1=" + (n == 1 ? "c0" : "c1") + ",avectorscope=r=" + fps + ":s=440x440:mode=lissajous:draw=line:zoom=" + String(zoom)
        \ + ",drawbox=0:0:440:440:white@0.35:1,format=yuv444p,setparams=range=tv:colorspace=bt709,pad=776:460:330:10:black[l];"
        \ + "[l][vol]overlay=44:10:format=yuv444" + marks, preroll=Ceil(c.FrameRate))
}

function LS_dB(int db)
{
    y = Round(10 + 440 * (0 - 0.0105 * db))
    return ",drawbox=40:" + String(y) + ":276:1:white@0.35:fill" + LS_Text(String(db), 6, Max(y - 6, 2), 13)
}

function LS_Text(string s, int x, int y, int size, string "color")
{
    return ",drawtext=fontfile='" + ReplaceStr(LS_font, ":", "\:") + "':text='" + s + "':x=" + String(x) + ":y=" + String(y)
        \ + ":fontsize=" + String(size) + ":fontcolor=" + Default(color, "white")
}

# a line across the waveform at level e (0 black, 1 white)
function LS_Line(float e, string s, float black, float white, string "color", int "size")
{
    y = Round((255.5 - (black + e * (white - black))) * 396 / 256)
    size = Default(size, 14)
    return ",drawbox=710:" + String(y) + ":704:1:" + Default(color, "yellow@0.45") + ":fill"
        \ + (s == "" ? "" : LS_Text(s, 1418, Min(Max(y - size / 2, 0), 384), size))
}

function LS_Volts(string mode, float black, float white)
{
    return LS_Line(0, "0.00V", black, white) + LS_Line(0.5, "0.35V", black, white, "yellow@0.25")
        \ + (mode == "HLG" ? LS_Line(0.75, "0.525V", black, white, "cyan@0.6") : "")
        \ + (mode == "PQ" ? LS_Line(LS_PQ(203), "0.406V", black, white, "cyan@0.6") : "")
        \ + LS_Line(1, "0.70V", black, white)
}

function LS_Nits(string mode, bool detailed, float black, float white)
{
    nits = mode == "SDR" ? [0, 10, 25, 50, 75, 100] : mode == "HLG" ? [0, 100, 203, 400, 600, 1000]
        \ : detailed ? [0, 10, 100, 203, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000] : [0, 10, 100, 203, 1000, 5000, 10000]
    s = ""
    for (i = 0, ArraySize(nits) - 1) {
        n = nits[i]
        e = mode == "SDR" ? Pow(n / 100., 1 / 2.4) : mode == "HLG" ? LS_HLG(n) : LS_PQ(n)
        s = s + LS_Line(e, detailed && (n == 6000 || n == 8000 || n == 9000) ? "" : String(n), black, white, n == 203 ? "cyan@0.6" : "yellow@0.45", detailed && mode == "PQ" ? 9 : 14)
    }
    return s
}

# SMPTE ST 2084
function LS_PQ(float nits)
{
    p = Pow(nits / 10000., 0.1593017578125)
    return Pow((0.8359375 + 18.8515625 * p) / (1 + 18.6875 * p), 78.84375)
}

# BT.2100 HLG on a display with 1000 nits (system gamma 1.2)
function LS_HLG(float nits)
{
    e = Pow(nits / 1000., 1 / 1.2)
    return e <= 1 / 12. ? Sqrt(3 * e) : 0.17883277 * Log(12 * e - 0.28466892) + 0.55991073
}

function LS_Targets(int m, bool full)
{
    return LS_Target(m, full, 1, 0, 0, "R") + LS_Target(m, full, 1, 0, 1, "Mg") + LS_Target(m, full, 0, 0, 1, "B")
        \ + LS_Target(m, full, 0, 1, 1, "Cy") + LS_Target(m, full, 0, 1, 0, "G") + LS_Target(m, full, 1, 1, 0, "Yl")
}

function LS_Target(int m, bool full, int r, int g, int b, string name)
{
    kr = m == 1 ? 0.2126 : m == 6 ? 0.299 : 0.2627
    kb = m == 1 ? 0.0722 : m == 6 ? 0.114 : 0.0593
    y  = kr * r + (1 - kr - kb) * g + kb * b
    a  = 0.75 * (full ? 255 : 224)
    px = Round(112 + (128.5 + a * (b - y) / (2 * (1 - kb))) * 480 / 256)
    py = Round(418 + (127.5 - a * (r - y) / (2 * (1 - kr))) * 480 / 256)
    return ",drawbox=" + String(px - 9) + ":" + String(py - 9) + ":19:19:white@0.7:1" + LS_Text(name, px + 12, py - 7, 13)
}

function LS_Prop(clip c, string name, int otherwise)
{
    try { v = c.propGetInt(name) } catch (e) { v = otherwise }
    return v
}

function LS_Hex(string s)
{
    s = ReplaceStr(s, Chr(13), "")
    h = ""
    for (i = 1, StrLen(s)) { h = h + Hex(Ord(MidStr(s, i, 1)), 2) }
    return h
}

# The scopes as compute shaders in mpv's format. LUMA and CHROMA are the planes of the clip: every pixel is counted in a
# buffer; the last pass draws the buffer (YUV, limited range). LEVELS: steps of the scopes, at most 1024.
function LS_Shader(int bits, float wave, float vect)
{
    s = """
//!BUFFER COUNT
//!VAR uint wav[720896]
//!VAR uint vec[1048576]
//!VAR uint sum[1024]
//!VAR uint top[3]
//!VAR uint low[3]
//!STORAGE

//!HOOK LUMA
//!BIND COUNT
//!SAVE NOTHING
//!WIDTH 1024
//!HEIGHT 1024
//!COMPUTE 32 32
//!DESC scope: clear
void hook() {
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x < 1024u && p.y < 1024u) {
        uint i = p.y * 1024u + p.x;
        vec[i] = 0u;
        if (i < 720896u) wav[i] = 0u;
        if (i < 1024u) sum[i] = 0u;
        if (i < 3u) { top[i] = 0u; low[i] = 0u; }
    }
    imageStore(out_image, ivec2(p), vec4(0.0));
}

//!HOOK LUMA
//!BIND HOOKED
//!BIND COUNT
//!SAVE NOTHING
//!COMPUTE 32 32
//!DESC scope: count Y
void hook() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy), size = ivec2(HOOKED_size);
    if (p.x < size.x && p.y < size.y) {
        uint v = uint(round(HOOKED_tex((vec2(p) + 0.5) * HOOKED_pt).r * @MAX@.0));
        int bins = min(size.x, 704);
        atomicAdd(wav[(v >> @SHIFT@) * 704u + uint(p.x * bins / size.x)], 1u);
        atomicAdd(sum[p.y & 1023], v);
        atomicMax(top[0], v);
        atomicMax(low[0], @MAX@u - v);
    }
    imageStore(out_image, p, vec4(0.0));
}

//!HOOK CHROMA
//!BIND HOOKED
//!BIND COUNT
//!SAVE NOTHING
//!COMPUTE 32 32
//!DESC scope: count UV
void hook() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy), size = ivec2(HOOKED_size);
    if (p.x < size.x && p.y < size.y) {
        uvec2 v = uvec2(round(HOOKED_tex((vec2(p) + 0.5) * HOOKED_pt).rg * @MAX@.0));
        atomicAdd(vec[(v.y >> @SHIFT@) * 1024u + (v.x >> @SHIFT@)], 1u);
        atomicMax(top[1], v.x); atomicMax(low[1], @MAX@u - v.x);
        atomicMax(top[2], v.y); atomicMax(low[2], @MAX@u - v.y);
    }
    imageStore(out_image, p, vec4(0.0));
}

//!HOOK OUTPUT
//!BIND LUMA
//!BIND CHROMA
//!BIND COUNT
//!COMPUTE 32 32
//!DESC scope: draw
const float LEVELS = @LEVELS@.0;
const uint FONT[10] = uint[10](0x7B6Fu, 0x2C97u, 0x73E7u, 0x73CFu, 0x5BC9u, 0x79CFu, 0x79EFu, 0x7249u, 0x7BEFu, 0x7BCFu);  // 3x5

float waveform(vec2 p) {       // p: pixel in the box of 704 x 396
    int w = int(LUMA_size.x), bins = min(w, 704);
    int x = int(p.x * float(bins) / 704.0);
    int cols = ((x + 1) * w + bins - 1) / bins - (x * w + bins - 1) / bins;    // source columns in this bin
    float a = (396.0 - p.y - 1.0) / 396.0 * LEVELS, b = (396.0 - p.y) / 396.0 * LEVELS, n = 0.0;
    for (int l = int(floor(a)); float(l) < b; l++)
        n += float(wav[l * 704 + x]) * (min(b, float(l + 1)) - max(a, float(l)));
    // share of the column's pixels, per 1/256 of the height
    return n / (b - a) * LEVELS / 256.0 / (float(cols) * LUMA_size.y);
}
float vectorscope(vec2 p) {    // p: pixel in the box of 480 x 480
    vec2 a = vec2(p.x, 479.0 - p.y) / 480.0 * LEVELS, b = a + LEVELS / 480.0;
    float n = 0.0;
    for (int y = int(floor(a.y)); float(y) < b.y; y++)
        for (int x = int(floor(a.x)); float(x) < b.x; x++)
            n += float(vec[y * 1024 + x]) * (min(b.x, float(x + 1)) - max(a.x, float(x))) * (min(b.y, float(y + 1)) - max(a.y, float(y)));
    float area = (b.x - a.x) * (b.y - a.y);
    return n / area * LEVELS * LEVELS / 65536.0 / (CHROMA_size.x * CHROMA_size.y);
}
bool number(ivec2 p, uint v, int decimals) {     // digits of 6 x 10 pixels, from p = (0, 0)
    if (p.x < 0 || p.y < 0 || p.y >= 10) return false;
    int len = 1;
    for (uint t = v / 10u; t > 0u; t /= 10u) len++;
    len = max(len, decimals + 1);
    if (decimals > 0) {
        int dot = (len - decimals) * 8;
        if (p.x >= dot && p.x < dot + 4) return p.x < dot + 2 && p.y >= 8;
        if (p.x >= dot) p.x -= 4;
    }
    int i = p.x / 8, x = p.x % 8 / 2;
    if (i >= len || x > 2) return false;
    for (int k = len - 1; k > i; k--) v /= 10u;
    return (FONT[v % 10u] >> uint(14 - (p.y / 2 * 3 + x)) & 1u) == 1u;
}
void hook() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    vec3 c = vec3(16.0, 128.0, 128.0);
    if (p.x >= 710 && p.x < 1414 && p.y < 396) {
        float v = 1.0 - exp(-waveform(vec2(p) - vec2(710.0, 0.0)) * @WAVE@);
        c = vec3(16.0 + 215.0 * v, 128.0 - 32.0 * sqrt(v) * (1.2 - v), 128.0 - 40.0 * sqrt(v) * (1.2 - v));
    } else if (p.x >= 112 && p.x < 592 && p.y >= 418 && p.y < 898) {
        vec2 q = vec2(p) - vec2(112.0, 418.0);
        float v = 1.0 - exp(-vectorscope(q) * @VECT@);
        v = sqrt(v);
        c = vec3(16.0 + 190.0 * v, 128.0 + (vec2(q.x, 479.0 - q.y) / 480.0 - 0.5) * 224.0 * min(v * 1.5, 1.0));
    } else if (p.x >= 48 && p.x < 112 && p.y >= 443 && p.y < 600) {
        ivec2 q = p - ivec2(48, 443);
        bool on = number(q, @MAX@u - low[0], 0) || number(q - ivec2(0, 40), top[0], 0)
               || number(q - ivec2(0, 70), @MAX@u - low[1], 0) || number(q - ivec2(0, 90), top[1], 0)
               || number(q - ivec2(0, 120), @MAX@u - low[2], 0) || number(q - ivec2(0, 140), top[2], 0);
        if (q.y >= 20 && q.y < 30) {
            float all = 0.0;
            for (int i = 0; i < 1024; i++) all += float(sum[i]) / (LUMA_size.x * LUMA_size.y);
            on = @BITS@ <= 10 ? number(q - ivec2(0, 20), uint(round(all * 10.0)), 1) : number(q - ivec2(0, 20), uint(round(all)), 0);
        }
        if (on) c.x = 235.0;
    }
    imageStore(out_image, p, vec4(c / 255.0, 1.0));
}
"""
    s = ReplaceStr(s, "@MAX@", String(BitLShift(1, bits) - 1))
    s = ReplaceStr(s, "@SHIFT@", String(Max(bits - 10, 0)))
    s = ReplaceStr(s, "@LEVELS@", String(BitLShift(1, Min(bits, 10))))
    s = ReplaceStr(s, "@BITS@", String(bits))
    s = ReplaceStr(s, "@WAVE@", String(60. * wave, "%.4f"))
    return ReplaceStr(s, "@VECT@", String(9000. * vect, "%.4f"))
}
