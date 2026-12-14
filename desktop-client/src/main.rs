#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod escl;
mod pdf;

use eframe::egui;
use escl::{Capabilities, Scanner, Source};
use std::sync::mpsc::{self, Receiver, Sender};

enum Message {
    Capabilities(Result<Capabilities, String>),
    Page(Vec<u8>),
    Done(Result<(), String>),
    Saved(Result<String, String>),
}

struct App {
    address: String,
    capabilities: Option<Capabilities>,
    source: Source,
    dpi: u32,
    pages: Vec<Vec<u8>>,
    thumbnails: Vec<egui::TextureHandle>,
    selected: Option<usize>,
    busy: bool,
    confirm_force: bool,
    status: String,
    sender: Sender<Message>,
    receiver: Receiver<Message>,
}

impl App {
    fn new(cc: &eframe::CreationContext<'_>) -> Self {
        install_font(&cc.egui_ctx);
        let mut style = (*cc.egui_ctx.style()).clone();
        style.visuals = egui::Visuals::light();
        style.visuals.widgets.noninteractive.corner_radius = egui::CornerRadius::same(10);
        style.visuals.widgets.inactive.corner_radius = egui::CornerRadius::same(10);
        style.visuals.widgets.hovered.corner_radius = egui::CornerRadius::same(10);
        style.visuals.widgets.active.corner_radius = egui::CornerRadius::same(10);
        style.spacing.item_spacing = egui::vec2(9.0, 8.0);
        style.spacing.button_padding = egui::vec2(12.0, 8.0);
        cc.egui_ctx.set_style(style);
        let (sender, receiver) = mpsc::channel();
        Self {
            address: "http://192.168.1.1:8090/eSCL".into(),
            capabilities: None,
            source: Source::Adf,
            dpi: 300,
            pages: Vec::new(),
            thumbnails: Vec::new(),
            selected: None,
            busy: false,
            confirm_force: false,
            status: "请输入 eSCL 服务地址，然后连接设备".into(),
            sender,
            receiver,
        }
    }

    fn connect(&mut self) {
        self.busy = true;
        self.status = "正在读取设备能力…".into();
        let address = self.address.clone();
        let sender = self.sender.clone();
        std::thread::spawn(move || {
            let result = Scanner::new(&address).and_then(|scanner| scanner.capabilities());
            let _ = sender.send(Message::Capabilities(result));
        });
    }

    fn scan(&mut self) {
        self.busy = true;
        self.status = "正在扫描…".into();
        let address = self.address.clone();
        let source = self.source;
        let dpi = self.dpi;
        let sender = self.sender.clone();
        std::thread::spawn(move || {
            let result = Scanner::new(&address).and_then(|scanner| {
                scanner.scan(source, dpi, |data| {
                    sender.send(Message::Page(data)).map_err(|e| e.to_string())
                })
            });
            let _ = sender.send(Message::Done(result));
        });
    }

    fn process_messages(&mut self, ctx: &egui::Context) {
        while let Ok(message) = self.receiver.try_recv() {
            match message {
                Message::Capabilities(Ok(c)) => {
                    self.status = format!(
                        "已连接：{}（ADF：{}，双面：{}）",
                        c.name,
                        if c.adf { "支持" } else { "未报告" },
                        if c.duplex { "支持" } else { "未报告" }
                    );
                    if !c.adf {
                        self.source = Source::Platen;
                    }
                    if self.pages.is_empty() && !c.resolutions.contains(&self.dpi) {
                        self.dpi = *c.resolutions.first().unwrap_or(&300);
                    }
                    self.capabilities = Some(c);
                    self.busy = false;
                }
                Message::Capabilities(Err(e)) => {
                    self.capabilities = None;
                    self.busy = false;
                    self.status = e;
                }
                Message::Page(data) => match image::load_from_memory(&data) {
                    Ok(img) => {
                        let thumb = img.thumbnail(640, 850).to_rgba8();
                        let size = [thumb.width() as usize, thumb.height() as usize];
                        let texture = ctx.load_texture(
                            format!("page-{}", self.pages.len()),
                            egui::ColorImage::from_rgba_unmultiplied(size, thumb.as_raw()),
                            egui::TextureOptions::LINEAR,
                        );
                        self.thumbnails.push(texture);
                        self.pages.push(data);
                        self.selected = Some(self.pages.len() - 1);
                        self.status = format!("已收到 {} 页，继续扫描…", self.pages.len());
                    }
                    Err(e) => self.status = format!("收到不支持的页面图像：{e}"),
                },
                Message::Done(result) => {
                    self.busy = false;
                    self.status = match result {
                        Ok(()) => format!("扫描完成，共 {} 页", self.pages.len()),
                        Err(e) => format!("扫描中断（已保留 {} 页）：{e}", self.pages.len()),
                    };
                }
                Message::Saved(result) => {
                    self.busy = false;
                    self.status = result.unwrap_or_else(|e| format!("导出失败：{e}"));
                }
            }
        }
    }
}

impl eframe::App for App {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.process_messages(ctx);
        let white = egui::Color32::from_rgb(255, 255, 255);
        let muted = egui::Color32::from_rgb(108, 116, 128);
        let blue = egui::Color32::from_rgb(37, 99, 235);
        egui::TopBottomPanel::top("header")
            .frame(
                egui::Frame::new()
                    .fill(white)
                    .inner_margin(egui::Margin::symmetric(28, 18)),
            )
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.vertical(|ui| {
                        ui.label(
                            egui::RichText::new("HPScan")
                                .size(25.0)
                                .strong()
                                .color(egui::Color32::from_rgb(26, 34, 48)),
                        );
                        ui.label(
                            egui::RichText::new("轻松扫描，整齐归档")
                                .size(12.0)
                                .color(muted),
                        );
                    });
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        ui.label(
                            egui::RichText::new(if self.busy {
                                "● 正在处理"
                            } else if self.capabilities.is_some() {
                                "● 已连接"
                            } else {
                                "○ 未连接"
                            })
                            .color(if self.capabilities.is_some() {
                                egui::Color32::from_rgb(21, 148, 99)
                            } else {
                                muted
                            }),
                        );
                    });
                });
            });
        egui::TopBottomPanel::bottom("status")
            .frame(
                egui::Frame::new()
                    .fill(white)
                    .inner_margin(egui::Margin::symmetric(28, 12)),
            )
            .show(ctx, |ui| {
                ui.label(egui::RichText::new(&self.status).size(12.0).color(muted));
            });
        egui::SidePanel::left("settings")
            .resizable(false)
            .exact_width(290.0)
            .frame(
                egui::Frame::new()
                    .fill(white)
                    .inner_margin(egui::Margin::symmetric(20, 22)),
            )
            .show(ctx, |ui| {
                ui.label(egui::RichText::new("扫描设置").size(18.0).strong());
                ui.add_space(22.0);
                ui.label(egui::RichText::new("设备地址").color(muted));
                if ui
                    .add_enabled(
                        !self.busy,
                        egui::TextEdit::singleline(&mut self.address).desired_width(250.0),
                    )
                    .changed()
                {
                    self.capabilities = None;
                }
                ui.add_space(8.0);
                if ui
                    .add_enabled(
                        !self.busy,
                        egui::Button::new("连接设备").min_size(egui::vec2(250.0, 34.0)),
                    )
                    .clicked()
                {
                    self.connect();
                }
                if let Some(c) = &self.capabilities {
                    ui.add_space(12.0);
                    ui.label(egui::RichText::new(&c.name).size(12.0).color(muted));
                }
                ui.add_space(26.0);
                ui.label(egui::RichText::new("扫描模式").color(muted));
                if let Some(c) = &self.capabilities {
                    egui::ComboBox::from_id_salt("source")
                        .width(245.0)
                        .selected_text(match self.source {
                            Source::Adf => "输稿器 · 单面",
                            Source::Duplex if c.duplex => "输稿器 · 自动双面",
                            Source::Duplex => "输稿器 · 强制双面",
                            Source::Platen => "平板扫描",
                        })
                        .show_ui(ui, |ui| {
                            if c.adf {
                                ui.selectable_value(&mut self.source, Source::Adf, "输稿器 · 单面");
                                ui.selectable_value(
                                    &mut self.source,
                                    Source::Duplex,
                                    if c.duplex {
                                        "输稿器 · 自动双面"
                                    } else {
                                        "输稿器 · 强制双面（实验性）"
                                    },
                                );
                            }
                            ui.selectable_value(&mut self.source, Source::Platen, "平板扫描");
                        });
                    if self.source == Source::Duplex && !c.duplex {
                        ui.add_space(6.0);
                        ui.label(
                            egui::RichText::new(
                                "设备未声明支持双面。强制模式可能失败或只扫描正面。",
                            )
                            .size(12.0)
                            .color(egui::Color32::from_rgb(176, 96, 35)),
                        );
                    }
                    ui.add_space(22.0);
                    ui.label(egui::RichText::new("分辨率").color(muted));
                    ui.add_enabled_ui(self.pages.is_empty() && !self.busy, |ui| {
                        egui::ComboBox::from_id_salt("dpi")
                            .width(245.0)
                            .selected_text(format!("{} DPI", self.dpi))
                            .show_ui(ui, |ui| {
                                for dpi in &c.resolutions {
                                    ui.selectable_value(&mut self.dpi, *dpi, format!("{dpi} DPI"));
                                }
                            });
                    });
                } else {
                    ui.label(
                        egui::RichText::new("连接后显示扫描选项")
                            .size(12.0)
                            .color(muted),
                    );
                }
                ui.add_space(30.0);
                let scan =
                    egui::Button::new(egui::RichText::new("开始扫描  →").color(white).strong())
                        .fill(blue)
                        .min_size(egui::vec2(250.0, 44.0));
                if ui
                    .add_enabled(!self.busy && self.capabilities.is_some(), scan)
                    .clicked()
                {
                    if self.source == Source::Duplex
                        && self.capabilities.as_ref().is_some_and(|c| !c.duplex)
                    {
                        self.confirm_force = true;
                    } else {
                        self.scan();
                    }
                }
                ui.add_space(8.0);
                if ui
                    .add_enabled(
                        !self.busy && !self.pages.is_empty(),
                        egui::Button::new("导出多页 PDF").min_size(egui::vec2(250.0, 40.0)),
                    )
                    .clicked()
                {
                    if let Some(path) = rfd::FileDialog::new()
                        .add_filter("PDF", &["pdf"])
                        .set_file_name("scan.pdf")
                        .save_file()
                    {
                        let pages = self.pages.clone();
                        let dpi = self.dpi;
                        let sender = self.sender.clone();
                        self.busy = true;
                        self.status = "正在导出 PDF…".into();
                        std::thread::spawn(move || {
                            let result = pdf::save(&path, &pages, dpi)
                                .map(|_| format!("已保存：{}", path.display()));
                            let _ = sender.send(Message::Saved(result));
                        });
                    }
                }
                ui.add_space(10.0);
                ui.label(
                    egui::RichText::new("扫描后可以追加页面，再统一导出。")
                        .size(12.0)
                        .color(muted),
                );
            });
        egui::SidePanel::right("pages")
            .resizable(false)
            .exact_width(198.0)
            .frame(
                egui::Frame::new()
                    .fill(white)
                    .inner_margin(egui::Margin::symmetric(16, 22)),
            )
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.label(
                        egui::RichText::new(format!("页面  {}", self.pages.len()))
                            .size(17.0)
                            .strong(),
                    );
                    if ui
                        .add_enabled(
                            !self.busy && !self.pages.is_empty(),
                            egui::Button::new("清空"),
                        )
                        .clicked()
                    {
                        self.pages.clear();
                        self.thumbnails.clear();
                        self.selected = None;
                    }
                });
                ui.add_space(14.0);
                egui::ScrollArea::vertical().show(ui, |ui| {
                    for i in 0..self.pages.len() {
                        let label = format!("{:02}   第 {} 页", i + 1, i + 1);
                        if ui
                            .add(
                                egui::Button::new(label)
                                    .selected(self.selected == Some(i))
                                    .min_size(egui::vec2(158.0, 38.0)),
                            )
                            .clicked()
                        {
                            self.selected = Some(i);
                        }
                    }
                });
                ui.add_space(12.0);
                if let Some(i) = self.selected {
                    ui.horizontal(|ui| {
                        if ui
                            .add_enabled(!self.busy && i > 0, egui::Button::new("上移"))
                            .clicked()
                        {
                            self.pages.swap(i, i - 1);
                            self.thumbnails.swap(i, i - 1);
                            self.selected = Some(i - 1);
                        }
                        if ui
                            .add_enabled(
                                !self.busy && i + 1 < self.pages.len(),
                                egui::Button::new("下移"),
                            )
                            .clicked()
                        {
                            self.pages.swap(i, i + 1);
                            self.thumbnails.swap(i, i + 1);
                            self.selected = Some(i + 1);
                        }
                        if ui
                            .add_enabled(!self.busy, egui::Button::new("删除"))
                            .clicked()
                        {
                            self.pages.remove(i);
                            let _ = self.thumbnails.remove(i);
                            self.selected = if self.pages.is_empty() {
                                None
                            } else {
                                Some(i.min(self.pages.len() - 1))
                            };
                        }
                    });
                }
            });
        egui::CentralPanel::default()
            .frame(
                egui::Frame::new()
                    .fill(egui::Color32::from_rgb(244, 246, 250))
                    .inner_margin(egui::Margin::same(28)),
            )
            .show(ctx, |ui| {
                ui.label(egui::RichText::new("预览").size(18.0).strong());
                ui.add_space(16.0);
                egui::Frame::new()
                    .fill(white)
                    .corner_radius(14)
                    .inner_margin(egui::Margin::same(22))
                    .show(ui, |ui| {
                        ui.set_min_size(ui.available_size());
                        if let Some(texture) = self.selected.and_then(|i| self.thumbnails.get(i)) {
                            ui.centered_and_justified(|ui| {
                                ui.add(
                                    egui::Image::new(texture)
                                        .max_size(ui.available_size() - egui::vec2(24.0, 24.0)),
                                );
                            });
                        } else {
                            ui.centered_and_justified(|ui| {
                                ui.label(
                                    egui::RichText::new("将纸张放入输稿器，点击开始扫描")
                                        .color(muted)
                                        .size(15.0),
                                );
                            });
                        }
                    });
            });
        if self.confirm_force {
            egui::Window::new("确认强制双面扫描").collapsible(false).resizable(false).anchor(egui::Align2::CENTER_CENTER, egui::vec2(0.0, 0.0)).show(ctx, |ui| {
                ui.label("扫描服务仅报告单面能力。强制发送双面参数可能失败，或只返回单面页面。请先用少量纸张测试。");
                ui.horizontal(|ui| {
                    if ui.button("取消").clicked() { self.confirm_force = false; }
                    if ui.button("仍然尝试").clicked() { self.confirm_force = false; self.scan(); }
                });
            });
        }
        if self.busy {
            ctx.request_repaint_after(std::time::Duration::from_millis(100));
        }
    }
}

fn install_font(ctx: &egui::Context) {
    let paths = [
        "C:/Windows/Fonts/msyh.ttc",
        "C:/Windows/Fonts/simhei.ttf",
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/STHeiti Medium.ttc",
    ];
    for path in paths {
        if let Ok(bytes) = std::fs::read(path) {
            let mut fonts = egui::FontDefinitions::default();
            fonts
                .font_data
                .insert("chinese".into(), egui::FontData::from_owned(bytes).into());
            for family in [egui::FontFamily::Proportional, egui::FontFamily::Monospace] {
                fonts
                    .families
                    .entry(family)
                    .or_default()
                    .insert(0, "chinese".into());
            }
            ctx.set_fonts(fonts);
            break;
        }
    }
}

fn main() -> eframe::Result {
    eframe::run_native(
        "HPScan",
        eframe::NativeOptions {
            viewport: egui::ViewportBuilder::default()
                .with_inner_size([1100.0, 720.0])
                .with_min_inner_size([900.0, 600.0]),
            ..Default::default()
        },
        Box::new(|cc| Ok(Box::new(App::new(cc)))),
    )
}
