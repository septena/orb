#!/usr/bin/env swift
// Generates orb/src/emoji_atlas.h: a compact 18x18 full-color Apple Color Emoji
// flash atlas for the ESP32-S3 AMOLED ring tiles (~192 bytes/emoji, 15-color
// per-glyph RGB565 palette with index 0 = transparent, sorted by FNV-1a hash of
// VS16-stripped UTF-8).
//
// Usage:
//   swiftc -O scripts/build_emoji_atlas.swift -o /tmp/build_emoji_atlas
//   /tmp/build_emoji_atlas ../septena/Septena/Shell/UI/EmojiPicker.swift src/emoji_atlas.h

import AppKit
import CoreGraphics
import CoreText
import Foundation

let SIZE = 18
let RENDER_SIZE = 44

func stripVS16(_ s: String) -> [UInt8] {
    var out = ""
    for scalar in s.unicodeScalars {
        if scalar.value == 0xFE0F { continue }
        out.unicodeScalars.append(scalar)
    }
    return Array(out.utf8)
}

func fnv1a32(_ bytes: [UInt8]) -> UInt32 {
    var h: UInt32 = 2166136261
    for b in bytes {
        h ^= UInt32(b)
        h = h &* 16777619
    }
    return h
}

func rgb565(_ r: Int, _ g: Int, _ b: Int) -> UInt16 {
    return UInt16(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3))
}

func renderEmoji(_ emoji: String, font: NSFont) -> [UInt8]? {
    let w = RENDER_SIZE
    let h = RENDER_SIZE
    var rgba = [UInt8](repeating: 0, count: w * h * 4)
    let cs = CGColorSpaceCreateDeviceRGB()
    guard let ctx = CGContext(
        data: &rgba,
        width: w,
        height: h,
        bitsPerComponent: 8,
        bytesPerRow: w * 4,
        space: cs,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    ) else { return nil }

    ctx.clear(CGRect(x: 0, y: 0, width: w, height: h))
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)

    let attrStr = NSAttributedString(string: emoji, attributes: [.font: font])
    let line = CTLineCreateWithAttributedString(attrStr)
    var ascent: CGFloat = 0
    var descent: CGFloat = 0
    var leading: CGFloat = 0
    let lineW = CGFloat(CTLineGetTypographicBounds(line, &ascent, &descent, &leading))
    if lineW <= 0 { return nil }

    // Reject if CoreText fell back to a non-emoji font (e.g., .notdef box or plain text glyph)
    let runs = CTLineGetGlyphRuns(line) as NSArray
    var usedEmojiFont = false
    for runObj in runs {
        let run = runObj as! CTRun
        let attrs = CTRunGetAttributes(run) as NSDictionary
        if let f = attrs[kCTFontAttributeName as String] {
            let ctFont = f as! CTFont
            let name = CTFontCopyPostScriptName(ctFont) as String
            if name.contains("Emoji") { usedEmojiFont = true }
        }
    }
    if !usedEmojiFont { return nil }

    let x = (CGFloat(w) - lineW) * 0.5
    let y = (CGFloat(h) - (ascent + descent)) * 0.5 + descent
    ctx.textPosition = CGPoint(x: x, y: y)
    CTLineDraw(line, ctx)

    // Find tight non-transparent bounding box
    var minX = w, maxX = -1, minY = h, maxY = -1
    for py in 0..<h {
        for px in 0..<w {
            let a = rgba[(py * w + px) * 4 + 3]
            if a > 20 {
                if px < minX { minX = px }
                if px > maxX { maxX = px }
                if py < minY { minY = py }
                if py > maxY { maxY = py }
            }
        }
    }
    if maxX < minX || maxY < minY { return nil }
    let bw = maxX - minX + 1
    let bh = maxY - minY + 1
    // Reject tiny dots or full-box .notdef tofu
    if bw < 6 || bh < 6 { return nil }

    guard let fullImg = ctx.makeImage() else { return nil }
    // CGImage cropping uses top-left origin matching our rgba array
    guard let cropped = fullImg.cropping(to: CGRect(x: minX, y: minY, width: bw, height: bh)) else { return nil }

    // Scale uniformly into 18x18 centered
    var outRgba = [UInt8](repeating: 0, count: SIZE * SIZE * 4)
    guard let dst = CGContext(
        data: &outRgba,
        width: SIZE,
        height: SIZE,
        bitsPerComponent: 8,
        bytesPerRow: SIZE * 4,
        space: cs,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    ) else { return nil }
    dst.clear(CGRect(x: 0, y: 0, width: SIZE, height: SIZE))
    dst.interpolationQuality = .high
    let pad: CGFloat = 0.5
    let avail = CGFloat(SIZE) - pad * 2.0
    let scale = min(avail / CGFloat(bw), avail / CGFloat(bh))
    let dw = CGFloat(bw) * scale
    let dh = CGFloat(bh) * scale
    let dx = (CGFloat(SIZE) - dw) * 0.5
    let dy = (CGFloat(SIZE) - dh) * 0.5
    dst.draw(cropped, in: CGRect(x: dx, y: dy, width: dw, height: dh))
    return outRgba
}

func pack15Color(_ rgba: [UInt8]) -> [UInt8] {
    // Collect visible pixels (already premultiplied on black by CGContext!)
    var pts: [(Int, Float, Float, Float)] = []
    pts.reserveCapacity(SIZE * SIZE)
    for i in 0..<(SIZE * SIZE) {
        let a = rgba[i * 4 + 3]
        if a < 28 { continue }
        let r = Float(rgba[i * 4 + 0])
        let g = Float(rgba[i * 4 + 1])
        let b = Float(rgba[i * 4 + 2])
        pts.append((i, r, g, b))
    }

    let K = 15
    var centers: [(Float, Float, Float)] = []
    if !pts.isEmpty {
        // Deterministic farthest-point seeding (fast k-means++ variant)
        centers.append((pts[pts.count / 2].1, pts[pts.count / 2].2, pts[pts.count / 2].3))
        while centers.count < min(K, pts.count) {
            var bestIdx = 0
            var bestDist: Float = -1
            for (pi, p) in pts.enumerated() {
                var minD: Float = 1e12
                for c in centers {
                    let dr = p.1 - c.0, dg = p.2 - c.1, db = p.3 - c.2
                    let d = dr * dr + dg * dg + db * db
                    if d < minD { minD = d }
                }
                if minD > bestDist {
                    bestDist = minD
                    bestIdx = pi
                }
            }
            if bestDist <= 1.0 { break }
            centers.append((pts[bestIdx].1, pts[bestIdx].2, pts[bestIdx].3))
        }
        // 10 Lloyd iterations
        var assign = [Int](repeating: 0, count: pts.count)
        for _ in 0..<10 {
            var sumR = [Float](repeating: 0, count: centers.count)
            var sumG = [Float](repeating: 0, count: centers.count)
            var sumB = [Float](repeating: 0, count: centers.count)
            var cnt = [Int](repeating: 0, count: centers.count)
            for (pi, p) in pts.enumerated() {
                var bestC = 0
                var bestD: Float = 1e12
                for ci in 0..<centers.count {
                    let dr = p.1 - centers[ci].0
                    let dg = p.2 - centers[ci].1
                    let db = p.3 - centers[ci].2
                    let d = dr * dr + dg * dg + db * db
                    if d < bestD { bestD = d; bestC = ci }
                }
                assign[pi] = bestC
                sumR[bestC] += p.1
                sumG[bestC] += p.2
                sumB[bestC] += p.3
                cnt[bestC] += 1
            }
            for ci in 0..<centers.count {
                if cnt[ci] > 0 {
                    let f = 1.0 / Float(cnt[ci])
                    centers[ci] = (sumR[ci] * f, sumG[ci] * f, sumB[ci] * f)
                }
            }
        }
    }

    // Build 30-byte palette + 162-byte 4-bit pixel index block = 192 bytes
    var out = [UInt8](repeating: 0, count: 30 + (SIZE * SIZE) / 2)
    var pal565 = [UInt16](repeating: 0, count: K)
    for ci in 0..<centers.count {
        let r = max(0, min(255, Int(centers[ci].0.rounded())))
        let g = max(0, min(255, Int(centers[ci].1.rounded())))
        let b = max(0, min(255, Int(centers[ci].2.rounded())))
        let c565 = rgb565(r, g, b)
        pal565[ci] = c565
        out[ci * 2] = UInt8(c565 & 0xFF)
        out[ci * 2 + 1] = UInt8((c565 >> 8) & 0xFF)
    }

    var nibbles = [UInt8](repeating: 0, count: SIZE * SIZE)
    for p in pts {
        var bestC = 0
        var bestD: Float = 1e12
        for ci in 0..<centers.count {
            let dr = p.1 - centers[ci].0
            let dg = p.2 - centers[ci].1
            let db = p.3 - centers[ci].2
            let d = dr * dr + dg * dg + db * db
            if d < bestD { bestD = d; bestC = ci }
        }
        nibbles[p.0] = UInt8(bestC + 1)
    }
    for i in 0..<((SIZE * SIZE) / 2) {
        out[30 + i] = (nibbles[i * 2] & 0x0F) | ((nibbles[i * 2 + 1] & 0x0F) << 4)
    }
    return out
}

// Collect candidate emojis:
// 1. All curated glyphs from EmojiPicker.swift (if path provided)
// 2. Important modern ZWJ sequences (including 🐦‍⬛, ❤️‍🔥, etc.)
// 3. All single-codepoint Unicode emoji across standard emoji blocks
var candidates: [String] = []
let args = CommandLine.arguments
let pickerPath = args.count > 1 ? args[1] : ""
let outPath = args.count > 2 ? args[2] : "src/emoji_atlas.h"

if !pickerPath.isEmpty, let src = try? String(contentsOfFile: pickerPath, encoding: .utf8) {
    let re = try! NSRegularExpression(pattern: #"glyph:\s*"([^"]+)""#)
    let ns = src as NSString
    for m in re.matches(in: src, range: NSRange(location: 0, length: ns.length)) {
        candidates.append(ns.substring(with: m.range(at: 1)))
    }
}

let extraZWJ = [
    "🐦‍⬛", "🐦‍🔥", "❤️‍🔥", "❤️‍🩹", "🏳️‍🌈", "🏳️‍⚧️", "🏴‍☠️", "🐻‍❄️", "🐕‍🦺", "🐈‍⬛",
    "😮‍💨", "😵‍💫", "😶‍🌫️", "🙂‍↔️", "🙂‍↕️", "👁️‍🗨️", "🍋‍🟩", "🍄‍🟫", "⛓️‍💥",
    "👨‍💻", "👩‍💻", "🧑‍💻", "👨‍🎨", "👩‍🎨", "🧑‍🎨", "👨‍🔬", "👩‍🔬", "🧑‍🔬",
    "👨‍🚀", "👩‍🚀", "🧑‍🚀", "👨‍🍳", "👩‍🍳", "🧑‍🍳", "👨‍🔧", "👩‍🔧", "🧑‍🔧",
    "👨‍🏫", "👩‍🏫", "🧑‍🏫", "👨‍⚕️", "👩‍⚕️", "🧑‍⚕️", "🏃‍♂️", "🏃‍♀️", "🚴‍♂️", "🚴‍♀️",
    "🏋️‍♂️", "🏋️‍♀️", "🧘‍♂️", "🧘‍♀️", "🏊‍♂️", "🏊‍♀️", "👨‍👩‍👧", "👨‍👩‍👧‍👦",
    "☑️", "🏆", "🧬", "🫀", "🏡", "🧊", "🪴", "💡", "💺", "📟", "🎯",
]
candidates.append(contentsOf: extraZWJ)

let ranges: [ClosedRange<UInt32>] = [
    0x203C...0x2049,
    0x2122...0x21AA,
    0x231A...0x23FA,
    0x24C2...0x27BF,
    0x2934...0x2B55,
    0x3030...0x3299,
    0x1F004...0x1F251,
    0x1F300...0x1F6FF,
    0x1F7E0...0x1F7EB,
    0x1F900...0x1FAFF,
]
for r in ranges {
    for cp in r {
        guard let sc = UnicodeScalar(cp) else { continue }
        // Exclude skin-tone modifiers themselves
        if cp >= 0x1F3FB && cp <= 0x1F3FF { continue }
        let props = sc.properties
        if props.isEmoji || props.isEmojiPresentation {
            // Append VS16 so CoreText picks the color emoji presentation for dual-presentation glyphs like ☑️, ☀️, ✈️
            var s = String(sc)
            if !props.isEmojiPresentation { s.unicodeScalars.append(UnicodeScalar(0xFE0F)!) }
            candidates.append(s)
        }
    }
}

guard let emojiFont = NSFont(name: "Apple Color Emoji", size: 32) else {
    fputs("error: Apple Color Emoji font not available\n", stderr)
    exit(1)
}

var seenHashes = Set<UInt32>()
var entries: [(hash: UInt32, glyph: String, data: [UInt8])] = []

for raw in candidates {
    let norm = stripVS16(raw)
    if norm.isEmpty { continue }
    let h = fnv1a32(norm)
    if seenHashes.contains(h) { continue }
    guard let rgba = renderEmoji(raw, font: emojiFont) else { continue }
    seenHashes.insert(h)
    entries.append((hash: h, glyph: raw, data: pack15Color(rgba)))
}

entries.sort { $0.hash < $1.hash }

// Emit C++ header
var out = """
// Generated by scripts/build_emoji_atlas.swift from Apple Color Emoji.
// \(entries.count) full-color 18x18 emoji sprites (15-color RGB565 palette + 4-bit indices = 192 B each).
// Lookup key: FNV-1a 32-bit hash of UTF-8 bytes with U+FE0F (VS16) stripped.
#pragma once
#include <stdint.h>

static const uint16_t EMOJI_COUNT = \(entries.count);
static const uint8_t EMOJI_SIZE = \(SIZE);
static const uint16_t EMOJI_STRIDE = 192;

static const uint32_t EMOJI_HASHES[EMOJI_COUNT] = {

"""

for (idx, e) in entries.enumerated() {
    out += String(format: "0x%08XU,", e.hash)
    out += (idx % 8 == 7) ? "\n" : " "
}
out += "\n};\n\nstatic const uint8_t EMOJI_DATA[EMOJI_COUNT * EMOJI_STRIDE] = {\n"
for e in entries {
    var line = ""
    for (i, b) in e.data.enumerated() {
        line += String(format: "0x%02X,", b)
        if i % 24 == 23 { line += "\n" }
    }
    out += line
}
out += "};\n"

try out.write(toFile: outPath, atomically: true, encoding: .utf8)
let totalBytes = entries.count * 196
print("Generated \(outPath): \(entries.count) emojis (\(totalBytes / 1024) KB flash)")
