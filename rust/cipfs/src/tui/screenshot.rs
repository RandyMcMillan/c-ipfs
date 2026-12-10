//! Headless screenshot export (`cipfs-tui --screenshot <dir>`).
//!
//! Renders every tab (plus the help overlay) through `draw()` on a
//! `TestBackend` and writes both a plain-text grid (for diffs) and a
//! Solarized Dark terminal-styled SVG (for docs/release notes). Zero extra
//! crate dependencies; CI additionally records the interactive binary via
//! VHS (`.github/vhs/tui.tape`).

use std::fs;
use std::io;
use std::path::Path;

use crossterm::event::KeyCode;
use ratatui::{
    backend::TestBackend,
    style::{Color, Modifier},
    Terminal,
};

use super::{draw, App, Tab};

pub const VIEWS: [(&str, Tab, bool); 5] = [
    ("node", Tab::Node, false),
    ("swarm", Tab::Swarm, false),
    ("pubsub", Tab::Pubsub, false),
    ("logs", Tab::Logs, false),
    ("help", Tab::Node, true),
];

// DejaVu Sans Mono advances 1233/2048 em (9.633px at 16px). Matching the
// grid to the font's natural advance keeps borders flush even in renderers
// that ignore SVG textLength (e.g. librsvg / rsvg-convert).
const CELL_W: f64 = 9.633;
const CELL_H: f64 = 21.0;
const FONT_SIZE: u32 = 16;
const PAD_X: f64 = 16.0;
const TITLE_H: f64 = 34.0;
const PAD_BOTTOM: f64 = 14.0;
const FONT_STACK: &str = "DejaVu Sans Mono, Menlo, Consolas, Liberation Mono, monospace";

#[derive(Clone, Copy, PartialEq, Eq)]
struct Pen {
    fg: Color,
    bg: Color,
    bold: bool,
    italic: bool,
    underline: bool,
    dim: bool,
}

fn pen_of(cell: &ratatui::buffer::Cell) -> Pen {
    let mut fg = cell.fg;
    let mut bg = cell.bg;
    if cell.modifier.contains(Modifier::REVERSED) {
        std::mem::swap(&mut fg, &mut bg);
    }
    Pen {
        fg,
        bg,
        bold: cell.modifier.contains(Modifier::BOLD),
        italic: cell.modifier.contains(Modifier::ITALIC),
        underline: cell.modifier.contains(Modifier::UNDERLINED),
        dim: cell.modifier.contains(Modifier::DIM),
    }
}

fn is_blank(cell: &ratatui::buffer::Cell) -> bool {
    cell.symbol() == " " && cell.bg == Color::Reset && !cell.modifier.contains(Modifier::REVERSED)
}

fn xml_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '&' => out.push_str("&amp;"),
            '<' => out.push_str("&lt;"),
            '>' => out.push_str("&gt;"),
            '"' => out.push_str("&quot;"),
            c => out.push(c),
        }
    }
    out
}

fn indexed_hex(i: u8) -> String {
    const ANSI: [&str; 16] = [
        "#073642", "#dc322f", "#859900", "#b58900", "#268bd2", "#d33682", "#2aa198", "#93a1a1",
        "#657b83", "#cb4b16", "#586e75", "#657b83", "#839496", "#6c71c4", "#8d71c7", "#eee8d5",
    ];
    match i {
        0..=15 => ANSI[i as usize].to_string(),
        16..=231 => {
            let n = i - 16;
            let comp = |v: u8| if v == 0 { 0 } else { 55 + 40 * v as u32 };
            format!(
                "#{:02x}{:02x}{:02x}",
                comp(n / 36),
                comp((n / 6) % 6),
                comp(n % 6)
            )
        }
        232..=255 => {
            let v = 8 + 10 * (i - 232) as u32;
            format!("#{v:02x}{v:02x}{v:02x}")
        }
    }
}

fn color_hex(c: Color, bold: bool) -> String {
    match c {
        Color::Reset => if bold { "#93a1a1" } else { "#839496" }.to_string(),
        Color::Black => "#073642".into(),
        Color::Red => "#dc322f".into(),
        Color::Green => "#859900".into(),
        Color::Yellow => "#b58900".into(),
        Color::Blue => "#268bd2".into(),
        Color::Magenta => "#d33682".into(),
        Color::Cyan => "#2aa198".into(),
        Color::Gray => "#93a1a1".into(),
        Color::DarkGray => "#657b83".into(),
        Color::LightRed => "#cb4b16".into(),
        Color::LightGreen => "#586e75".into(),
        Color::LightYellow => "#fdf6e3".into(),
        Color::LightBlue => "#6c71c4".into(),
        Color::LightMagenta => "#8d71c7".into(),
        Color::LightCyan => "#93a1a1".into(),
        Color::White => "#eee8d5".into(),
        Color::Rgb(r, g, b) => format!("#{r:02x}{g:02x}{b:02x}"),
        Color::Indexed(i) => indexed_hex(i),
    }
}

/// Render one view on a fresh `TestBackend`; returns `(svg, plain_text)`.
pub fn render_view(
    app: &mut App,
    tab: Tab,
    help: bool,
    width: u16,
    height: u16,
) -> (String, String) {
    app.tab = tab;
    if app.show_help() != help {
        app.on_key(KeyCode::Char('?'));
    }
    let backend = TestBackend::new(width, height);
    let mut terminal = Terminal::new(backend).expect("TestBackend terminal");
    terminal.draw(|f| draw(f, app)).expect("TestBackend draw");
    let buf = terminal.backend().buffer();
    let area = buf.area;

    let mut text = String::new();
    for y in 0..area.height {
        let row: String = (0..area.width).map(|x| buf[(x, y)].symbol()).collect();
        text.push_str(row.trim_end());
        text.push('\n');
    }

    let w = area.width as f64 * CELL_W + PAD_X * 2.0;
    let h = TITLE_H + area.height as f64 * CELL_H + PAD_BOTTOM;
    let mut svg = String::new();
    svg.push_str(&format!(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{w:.0}\" height=\"{h:.0}\" viewBox=\"0 0 {w:.0} {h:.0}\">\n"
    ));
    svg.push_str(&format!(
        "<rect width=\"{w:.0}\" height=\"{h:.0}\" rx=\"8\" fill=\"#002b36\"/>\n"
    ));
    for (cx, fill) in [(18.0, "#ff5f56"), (36.0, "#ffbd2e"), (54.0, "#27c93f")] {
        svg.push_str(&format!(
            "<circle cx=\"{cx}\" cy=\"17\" r=\"6\" fill=\"{fill}\"/>\n"
        ));
    }
    svg.push_str(&format!(
        "<text x=\"{:.0}\" y=\"22\" text-anchor=\"middle\" fill=\"#93a1a1\" font-size=\"13\" font-family=\"{FONT_STACK}\">cipfs-tui — {}</text>\n",
        w / 2.0,
        xml_escape(tab.label())
    ));
    svg.push_str(&format!(
        "<line x1=\"0\" y1=\"{TITLE_H}\" x2=\"{w:.0}\" y2=\"{TITLE_H}\" stroke=\"#073642\"/>\n"
    ));

    for y in 0..area.height {
        let py = TITLE_H + y as f64 * CELL_H;
        let baseline = py + 15.0;
        let mut x = 0;
        while x < area.width {
            let first = &buf[(x, y)];
            if is_blank(first) {
                x += 1;
                continue;
            }
            let pen = pen_of(first);
            let start = x;
            let mut run = String::new();
            while x < area.width {
                let c = &buf[(x, y)];
                if pen_of(c) != pen {
                    break;
                }
                if is_blank(c) {
                    // Keep interior single spaces inside the run so words
                    // stay searchable/copyable as one SVG <text> node.
                    if x + 1 < area.width
                        && !is_blank(&buf[(x + 1, y)])
                        && pen_of(&buf[(x + 1, y)]) == pen
                    {
                        run.push(' ');
                        x += 1;
                        continue;
                    }
                    break;
                }
                run.push_str(c.symbol());
                x += 1;
            }
            let px = PAD_X + start as f64 * CELL_W;
            let rw = (x - start) as f64 * CELL_W;
            let fg = color_hex(pen.fg, pen.bold);
            if pen.bg != Color::Reset {
                let bg = color_hex(pen.bg, false);
                svg.push_str(&format!(
                    "<rect x=\"{px:.1}\" y=\"{py:.1}\" width=\"{rw:.1}\" height=\"{CELL_H}\" fill=\"{bg}\"/>\n"
                ));
            }
            let mut attrs = String::new();
            if pen.bold {
                attrs.push_str(" font-weight=\"bold\"");
            }
            if pen.italic {
                attrs.push_str(" font-style=\"italic\"");
            }
            if pen.underline {
                attrs.push_str(" text-decoration=\"underline\"");
            }
            if pen.dim {
                attrs.push_str(" opacity=\"0.6\"");
            }
            let len_attr = if run.chars().count() > 1 {
                format!(" textLength=\"{rw:.1}\" lengthAdjust=\"spacing\"")
            } else {
                String::new()
            };
            svg.push_str(&format!(
                "<text x=\"{px:.1}\" y=\"{baseline:.1}\" fill=\"{fg}\" font-size=\"{FONT_SIZE}\" font-family=\"{FONT_STACK}\" xml:space=\"preserve\"{attrs}{len_attr}>{}</text>\n",
                xml_escape(&run)
            ));
        }
    }
    svg.push_str("</svg>\n");
    (svg, text)
}

/// Write all five views into `dir` as `tui-<view>.svg` + `tui-<view>.txt`.
pub fn write_all(dir: &Path, app: &mut App) -> io::Result<()> {
    fs::create_dir_all(dir)?;
    for (name, tab, help) in VIEWS {
        let (svg, text) = render_view(app, tab, help, 100, 30);
        fs::write(dir.join(format!("tui-{name}.svg")), svg)?;
        fs::write(dir.join(format!("tui-{name}.txt")), text)?;
    }
    Ok(())
}
