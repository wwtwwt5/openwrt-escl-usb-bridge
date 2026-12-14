use image::GenericImageView;
use lopdf::{dictionary, Document, Object, Stream};
use std::path::Path;

pub fn save(path: &Path, pages: &[Vec<u8>], dpi: u32) -> Result<(), String> {
    if pages.is_empty() {
        return Err("没有可导出的页面".into());
    }
    let mut doc = Document::with_version("1.5");
    let pages_id = doc.new_object_id();
    let mut kids = Vec::new();
    for (index, data) in pages.iter().enumerate() {
        let image = image::load_from_memory(data)
            .map_err(|e| format!("第 {} 页图像无效: {e}", index + 1))?;
        let (width, height) = image.dimensions();
        let mut jpg = std::io::Cursor::new(Vec::new());
        image::DynamicImage::ImageRgb8(image.to_rgb8())
            .write_to(&mut jpg, image::ImageFormat::Jpeg)
            .map_err(|e| e.to_string())?;
        let image_id = doc.add_object(Stream::new(
            dictionary! {
                "Type" => "XObject", "Subtype" => "Image", "Width" => width as i64,
                "Height" => height as i64, "ColorSpace" => "DeviceRGB", "BitsPerComponent" => 8,
                "Filter" => "DCTDecode"
            },
            jpg.into_inner(),
        ));
        let width_pt = width as f64 * 72.0 / dpi as f64;
        let height_pt = height as f64 * 72.0 / dpi as f64;
        let content = format!("q {width_pt:.3} 0 0 {height_pt:.3} 0 0 cm /Im0 Do Q");
        let contents_id = doc.add_object(Stream::new(dictionary! {}, content.into_bytes()));
        let page_id = doc.add_object(dictionary! {
            "Type" => "Page", "Parent" => pages_id,
            "MediaBox" => vec![0.into(), 0.into(), Object::Real(width_pt as f32), Object::Real(height_pt as f32)],
            "Resources" => dictionary! { "XObject" => dictionary! { "Im0" => image_id } },
            "Contents" => contents_id
        });
        kids.push(Object::Reference(page_id));
    }
    doc.objects.insert(
        pages_id,
        Object::Dictionary(
            dictionary! { "Type" => "Pages", "Kids" => kids, "Count" => pages.len() as i64 },
        ),
    );
    let catalog = doc.add_object(dictionary! { "Type" => "Catalog", "Pages" => pages_id });
    doc.trailer.set("Root", catalog);
    doc.compress();
    doc.save(path).map_err(|e| e.to_string())?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn export_two_pages() {
        let mut bytes = std::io::Cursor::new(Vec::new());
        image::DynamicImage::new_rgb8(20, 30)
            .write_to(&mut bytes, image::ImageFormat::Png)
            .unwrap();
        let path = std::env::temp_dir().join(format!("hpscan-test-{}.pdf", std::process::id()));
        save(&path, &[bytes.get_ref().clone(), bytes.into_inner()], 300).unwrap();
        let doc = Document::load(&path).unwrap();
        assert_eq!(doc.get_pages().len(), 2);
        std::fs::remove_file(path).unwrap();
    }
}
