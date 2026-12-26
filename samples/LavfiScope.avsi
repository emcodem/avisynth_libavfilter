# LavfiScope: picture, luma waveform, vectorscope, audio meters and Lissajous on one 1480x920 screen.
# The layout follows FranceBB's VideoTek (https://github.com/FranceBB/VideoTek); the scopes are FFmpeg filters, run by avslavfi.
#
#   LavfiScope()                               volts scale; SDR, HLG or PQ from _Transfer, else SDR
#   LavfiScope(mode="PQ", type="nits")         mode: SDR, HLG, PQ     type: volts, nits
#
#   detailed    PQ nits: a line every 1000 nits
#   targets     vectorscope: boxes of the 75% colour bars
#   wave, vect  brightness of waveform and vectorscope, 1 is normal
#   zoom        Lissajous: 1: full scale at the border; 2: -6 dB at the border
#   matrix      "601", "709" or "2020": instead of what the clip says
#   gpu         true: waveform and vectorscope by a Vulkan shader (LS_Shader), run by libplacebo;
#               false: by the FFmpeg filters waveform and vectorscope on the CPU. Both count every pixel.
#   threads     of the Prefetch at the end of the scope, 4; 0: none, for scripts with a Prefetch of their own behind it
#               (two of them are slower than one)
#
# _Matrix and _ColorRange of the clip count. Without them: limited range; 601 up to 576 lines, 2020 for UHD with 10 bit
# or more, else 709.

# compiled shaders, for fast jumps: small files LavfiScope_cache* next to this file
global LS_cache = ReplaceStr(ReplaceStr(ScriptDir() + "LavfiScope_cache_", "\", "/"), ":", "\:")

function LavfiScope(clip c, string "mode", string "type", bool "detailed", bool "targets", float "wave", float "vect", float "zoom", string "matrix", bool "gpu", int "threads")
{
    Assert(c.HasVideo, "LavfiScope: the clip has no picture")
    transfer = LS_Prop(c, "_Transfer", 2)
    mode    = UCase(Default(mode, transfer == 16 ? "PQ" : transfer == 18 ? "HLG" : "SDR"))
    type    = LCase(Default(type, "volts"))
    matrix  = Default(matrix, "")
    wave    = Default(wave, 1.0)
    vect    = Default(vect, 1.0)
    gpu     = Default(gpu, true)
    threads = Default(threads, 4)
    Assert(mode == "SDR" || mode == "HLG" || mode == "PQ", "LavfiScope: mode must be SDR, HLG or PQ")
    Assert(type == "volts" || type == "nits", "LavfiScope: type must be volts or nits")
    Assert(matrix == "" || matrix == "601" || matrix == "709" || matrix == "2020", "LavfiScope: matrix must be 601, 709 or 2020")

    # y: the clip as planar YUV 4:2:0, 4:2:2 or 4:4:4 that says its colours
    y = c.IsRGB ? c.ConvertToYUV444(matrix="Rec709") : c.IsY ? c.ConvertToYUV420() : c.IsYUVA ? c.RemoveAlphaPlane()
        \ : c.IsYUY2 ? c.ConvertToYV16() : c.IsYV411 ? c.Lavfi("scale=flags=neighbor,format=yuv422p", preroll=1) : c
    m = LS_Prop(y, "_Matrix", 2)
    r = LS_Prop(y, "_ColorRange", -1)
    guess  = matrix == "" && m != 1 && m != 5 && m != 6 && m != 9 && m != 10
    matrix = matrix != "" ? matrix : m == 1 ? "709" : m == 5 || m == 6 ? "601" : m == 9 || m == 10 ? "2020"
        \  : c.Height <= 576 ? "601" : c.BitsPerComponent >= 10 && (c.Width >= 3840 || c.Height >= 2160) ? "2020" : "709"
    full = r == 0
    y = y.propSet("_Matrix", matrix == "709" ? 1 : matrix == "601" ? 6 : 9).propSet("_ColorRange", full ? 0 : 1)

    # the pictures, each a filter of its own: Prefetch runs them at the same time
    small = y.LS_Run("scale=w='trunc(min(704,396*dar)/2)*2':h='trunc(min(396,704/dar)/2)*2':out_color_matrix=bt709:out_range=tv")
    if (gpu) {
        # (full range: the shader gets the values as they are)
        scopes = y.LavfiVk("setparams=range=pc,libplacebo=w=1480:h=920:format=yuv444p:range=tv:colorspace=bt709:dithering=none:peak_detect=0"
            \ + ":shader_cache='" + LS_cache + "':custom_shader_bin=" + LS_Hex(LS_Shader(y.BitsPerComponent, wave, vect))
            \ + ",hwdownload,format=yuv444p,setsar=1,setparams=range=tv:colorspace=bt709", preroll=1)
    } else {
        waves = y.LS_Run("format=yuv444p,waveform=components=1:tint0=-0.25:tint1=-0.25:intensity=" + LS_Limit(35. / y.Height * wave) + ",scale=704:396")
        vects = y.LS_Run("scale=flags=neighbor,format=yuv444p,vectorscope=mode=color3:intensity=" + LS_Limit(12000. / y.Width / y.Height * vect) + ",scale=480:480:flags=neighbor")
        scopes = Lavfi(waves, vects, "[0:v]pad=1480:920:710:0:black[a];[a][1:v]overlay=112:418:format=yuv444", preroll=1)
    }

    # put together, with the scales
    info = String(c.Width) + "x" + String(c.Height) + "  " + String(c.FrameRate, "%.3f") + " fps  " + c.PixelType + "  " + String(c.BitsPerComponent) + " bit  Rec."
        \ + matrix + (guess ? " (assumed)" : "") + (full ? "  full" : "  limited") + (r < 0 ? " (assumed)" : "") + "  " + mode
    v = Lavfi(scopes, small, "[0:v][1:v]overlay=(704-w)/2:(396-h)/2:format=yuv444"
        \ + LS_Scale(mode, type, Default(detailed, false), full)
        \ + ",drawbox=112:418:480:480:white@0.35:1,drawbox=112:657:480:1:white@0.25:fill,drawbox=351:418:1:480:white@0.25:fill"
        \ + (Default(targets, true) ? LS_Targets(matrix, full) : "")
        \ + LS_Text(String(y.BitsPerComponent) + " bit values", 8, 418, 12, "gray") + LS_Text(info, 8, 901, 14)
        \ + (c.HasAudio ? "" : LS_Text("no audio", 1040, 640, 18, "gray")), preroll=1)
    v = c.HasAudio ? Lavfi(v, LS_Audio(c, Default(zoom, 1.0)), "[0:v][1:v]overlay=700:428:format=yuv444", preroll=1) : v

    # the numbers of each frame, by AviSynth
    v = v.ScriptClip(function [y] () {
        numbers = "Y min " + String(y.YPlaneMin()) + "\nY avg " + String(y.AverageLuma(), "%.1f") + "\nY max " + String(y.YPlaneMax())
            \ + "\n\nU min " + String(y.UPlaneMin()) + "\nU max " + String(y.UPlaneMax()) + "\n\nV min " + String(y.VPlaneMin()) + "\nV max " + String(y.VPlaneMax())
        n = Round(y.FrameRate)
        s = current_frame / n
        time = String(s / 3600, "%02.0f") + ":" + String(s / 60 % 60, "%02.0f") + ":" + String(s % 60, "%02.0f") + ":" + String(current_frame % n, "%02.0f")
        Text(numbers, x=8, y=438, size=14, text_color=$FFFFFF, halo_color=$FF000000, lsp=2)
        Text(time, x=1360, y=899, size=18, text_color=$FFFFFF, halo_color=$FF000000)
    })
    return threads > 0 ? v.Prefetch(threads) : v
}

function LS_Run(clip c, string graph)
{
    return c.Lavfi(graph + ",setsar=1,format=yuv444p,setparams=range=tv:colorspace=bt709", preroll=1)
}

function LS_Limit(float intensity)
{
    return String(Min(Max(intensity, 0.004), 1))
}

function LS_Prop(clip c, string name, int otherwise)
{
    try { v = c.propGetInt(name) } catch (e) { v = otherwise }
    return v
}

function LS_Text(string s, int x, int y, int size, string "color")
{
    return ",drawtext=fontfile='C\:/Windows/Fonts/consola.ttf':text='" + s + "':x=" + String(x) + ":y=" + String(y)
        \ + ":fontsize=" + String(size) + ":fontcolor=" + Default(color, "white")
}

function LS_Audio(clip c, float zoom)
{
    fps  = String(c.FrameRateNumerator) + "/" + String(c.FrameRateDenominator)
    lane = Max(Int(270 / c.AudioChannels), 8)         # width of a channel with its gap
    marks = ""
    dbs = [0, -9, -18, -30, -40, -60]
    for (i = 0, ArraySize(dbs) - 1) {                 # showvolume's logarithmic scale: 1 + 0.21 * log10(level) of the height
        y = Round(10 - 440 * 0.0105 * dbs[i])
        marks = marks + ",drawbox=40:" + String(y) + ":276:1:white@0.35:fill" + LS_Text(String(dbs[i]), 6, Max(y - 6, 2), 13)
    }
    return c.Lavfi("[0:a]asplit[a][b];"
        \ + "[a]showvolume=r=" + fps + ":o=v:w=440:h=" + String(lane - 4) + ":b=4:f=0.5:dm=1:t=0:v=0:ds=log,format=yuv444p,setparams=range=tv:colorspace=bt709[vol];"
        \ + "[b]pan=stereo|c0=c0|c1=" + (c.AudioChannels == 1 ? "c0" : "c1") + ",avectorscope=r=" + fps + ":s=440x440:mode=lissajous:draw=line:zoom=" + String(zoom)
        \ + ",drawbox=0:0:440:440:white@0.35:1,format=yuv444p,setparams=range=tv:colorspace=bt709,pad=776:460:330:10:black[l];"
        \ + "[l][vol]overlay=44:10:format=yuv444" + marks, preroll=Ceil(c.FrameRate))
}

# the lines across the waveform; blue: reference white of HDR, 203 nits
function LS_Scale(string mode, string type, bool detailed, bool full)
{
    volts = type == "volts"
    nits = mode == "SDR" ? [0, 10, 25, 50, 75, 100] : mode == "HLG" ? [0, 100, 203, 400, 600, 1000]
        \ : detailed ? [0, 10, 100, 203, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000] : [0, 10, 100, 203, 1000, 5000, 10000]
    levels = volts ? (mode == "SDR" ? [0, 0.5, 1] : [0, 0.5, 1, LS_Level(mode, 203)]) : nits
    s = ""
    for (i = 0, ArraySize(levels) - 1) {
        n = levels[i]
        e = volts ? n : LS_Level(mode, n)             # 0 black, 1 white
        y = Round((255.5 - (full ? e * 255 : 16 + e * 219)) * 396 / 256)
        text = volts ? String(e * 0.7, i == 3 ? "%.3fV" : "%.2fV") : detailed && (n == 3000 || n == 5000 || n > 6000 && n < 10000) ? "" : String(n)
        s = s + ",drawbox=710:" + String(y) + ":704:1:" + ((volts ? i == 3 : n == 203) ? "cyan@0.6" : "yellow@0.45") + ":fill"
            \ + (text == "" ? "" : LS_Text(text, 1418, Min(Max(y - 7, 0), 384), 14))
    }
    return s
}

# the signal of a brightness: gamma 2.4, HLG on a display with 1000 nits (BT.2100, system gamma 1.2) or PQ (SMPTE ST 2084)
function LS_Level(string mode, float nits)
{
    e = Pow(nits / 1000., 1 / 1.2)
    p = Pow(nits / 10000., 0.1593017578125)
    return mode == "SDR" ? Pow(nits / 100., 1 / 2.4) : mode == "PQ" ? Pow((0.8359375 + 18.8515625 * p) / (1 + 18.6875 * p), 78.84375)
        \ : e <= 1 / 12. ? Sqrt(3 * e) : 0.17883277 * Log(12 * e - 0.28466892) + 0.55991073
}

# the 75% colour bars in the vectorscope
function LS_Targets(string matrix, bool full)
{
    kr = matrix == "709" ? 0.2126 : matrix == "601" ? 0.299 : 0.2627
    kb = matrix == "709" ? 0.0722 : matrix == "601" ? 0.114 : 0.0593
    a  = 0.75 * (full ? 255 : 224)
    s  = ""
    bars = [["R", 1, 0, 0], ["Mg", 1, 0, 1], ["B", 0, 0, 1], ["Cy", 0, 1, 1], ["G", 0, 1, 0], ["Yl", 1, 1, 0]]
    for (i = 0, ArraySize(bars) - 1) {
        t = bars[i]
        y = kr * t[1] + (1 - kr - kb) * t[2] + kb * t[3]
        px = Round(112 + (128.5 + a * (t[3] - y) / (2 * (1 - kb))) * 480 / 256)
        py = Round(418 + (127.5 - a * (t[1] - y) / (2 * (1 - kr))) * 480 / 256)
        s = s + ",drawbox=" + String(px - 9) + ":" + String(py - 9) + ":19:19:white@0.7:1" + LS_Text(t[0], px + 12, py - 7, 13)
    }
    return s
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
    }
    imageStore(out_image, p, vec4(c / 255.0, 1.0));
}
"""
    s = ReplaceStr(s, "@MAX@", String(BitLShift(1, bits) - 1))
    s = ReplaceStr(s, "@SHIFT@", String(Max(bits - 10, 0)))
    s = ReplaceStr(s, "@LEVELS@", String(BitLShift(1, Min(bits, 10))))
    s = ReplaceStr(s, "@WAVE@", String(60. * wave, "%.4f"))
    return ReplaceStr(s, "@VECT@", String(9000. * vect, "%.4f"))
}
