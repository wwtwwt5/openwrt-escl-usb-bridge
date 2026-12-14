use std::time::Duration;

use reqwest::blocking::Client;
use reqwest::header::{ACCEPT, CONTENT_TYPE, LOCATION};
use url::Url;

#[derive(Clone, Debug)]
pub struct Capabilities {
    pub name: String,
    pub adf: bool,
    pub duplex: bool,
    pub resolutions: Vec<u32>,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Source {
    Platen,
    Adf,
    Duplex,
}

pub struct Scanner {
    client: Client,
    base: Url,
}

impl Scanner {
    pub fn new(address: &str) -> Result<Self, String> {
        let address = address.trim().trim_end_matches('/');
        let address = if address.contains("://") {
            address.to_owned()
        } else {
            format!("http://{address}")
        };
        let mut base = Url::parse(&address).map_err(|e| e.to_string())?;
        if !matches!(base.scheme(), "http" | "https")
            || base.host_str().is_none()
            || base.username() != ""
            || base.password().is_some()
        {
            return Err("请输入不含账号密码的 HTTP(S) 地址".into());
        }
        let path = base.path().trim_end_matches('/').to_owned();
        if !path.ends_with("/eSCL") {
            base.set_path(&format!("{path}/eSCL"));
        }
        let client = Client::builder()
            .timeout(Duration::from_secs(45))
            .build()
            .map_err(|e| e.to_string())?;
        Ok(Self { client, base })
    }

    fn endpoint(&self, path: &str) -> Result<Url, String> {
        self.base
            .join(&format!(
                "{}/{}",
                self.base.path().trim_end_matches('/'),
                path
            ))
            .map_err(|e| e.to_string())
    }

    pub fn capabilities(&self) -> Result<Capabilities, String> {
        let response = self
            .client
            .get(self.endpoint("ScannerCapabilities")?)
            .send()
            .map_err(|e| e.to_string())?;
        let response = response
            .error_for_status()
            .map_err(|e| format!("读取设备能力失败: {e}；请检查 eSCL 地址和端口"))?;
        let body = response.text().map_err(|e| e.to_string())?;
        parse_capabilities(&body)
    }

    pub fn scan<F>(&self, source: Source, dpi: u32, mut on_page: F) -> Result<(), String>
    where
        F: FnMut(Vec<u8>) -> Result<(), String>,
    {
        let input = match source {
            Source::Platen => "Platen",
            Source::Adf => "Feeder",
            Source::Duplex => "Feeder",
        };
        let intent = if source == Source::Duplex {
            "<scan:Duplex>true</scan:Duplex>"
        } else {
            ""
        };
        let xml = format!("<?xml version=\"1.0\" encoding=\"UTF-8\"?><scan:ScanSettings xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\"><pwg:Version>2.0</pwg:Version><pwg:InputSource>{input}</pwg:InputSource><scan:XResolution>{dpi}</scan:XResolution><scan:YResolution>{dpi}</scan:YResolution><scan:ColorMode>RGB24</scan:ColorMode><pwg:DocumentFormat>image/jpeg</pwg:DocumentFormat>{intent}</scan:ScanSettings>");
        let response = self
            .client
            .post(self.endpoint("ScanJobs")?)
            .header(CONTENT_TYPE, "text/xml")
            .body(xml)
            .send()
            .map_err(|e| e.to_string())?;
        if !response.status().is_success() {
            return Err(format!("创建扫描任务失败: HTTP {}", response.status()));
        }
        let location = response
            .headers()
            .get(LOCATION)
            .ok_or("设备没有返回扫描任务 Location")?
            .to_str()
            .map_err(|e| e.to_string())?;
        let job = self
            .base
            .join(location)
            .or_else(|_| Url::parse(location))
            .map_err(|e| e.to_string())?;
        if job.origin() != self.base.origin() {
            return Err("设备返回了跨站扫描任务地址，已拒绝访问".into());
        }
        let page_url = job
            .join(&format!(
                "{}/NextDocument",
                job.path().trim_end_matches('/')
            ))
            .map_err(|e| e.to_string())?;
        let mut pages = 0;
        loop {
            let response = self
                .client
                .get(page_url.clone())
                .header(ACCEPT, "image/jpeg, image/png, image/tiff")
                .send()
                .map_err(|e| e.to_string())?;
            match response.status().as_u16() {
                409 if pages > 0 && self.job_completed(&job, pages)? => return Ok(()),
                404 | 410 if pages > 0 => return Ok(()),
                404 | 410 => {
                    return Err("未取得页面：检查 ADF 是否装纸，或设备是否支持此扫描设置".into())
                }
                204 if pages > 0 => return Ok(()),
                _ => {}
            }
            let response = response
                .error_for_status()
                .map_err(|e| format!("读取扫描页面失败: {e}"))?;
            let data = response.bytes().map_err(|e| e.to_string())?.to_vec();
            if data.is_empty() {
                return if pages > 0 {
                    Ok(())
                } else {
                    Err("设备返回空白页面".into())
                };
            }
            on_page(data)?;
            pages += 1;
            if pages >= 500 {
                return Err("已达到 500 页安全上限".into());
            }
            if source == Source::Platen {
                return Ok(());
            }
        }
    }
    fn job_completed(&self, job: &Url, pages: usize) -> Result<bool, String> {
        let response = self
            .client
            .get(self.endpoint("ScannerStatus")?)
            .send()
            .map_err(|e| format!("读取扫描任务状态失败: {e}"))?;
        let body = response
            .error_for_status()
            .map_err(|e| format!("读取扫描任务状态失败: {e}"))?
            .text()
            .map_err(|e| e.to_string())?;
        Ok(job_finished_successfully(&body, job.path(), pages))
    }
}

fn job_finished_successfully(xml: &str, job_path: &str, pages: usize) -> bool {
    let Ok(doc) = roxmltree::Document::parse(xml) else {
        return false;
    };
    doc.descendants()
        .filter(|node| node.tag_name().name() == "JobInfo")
        .any(|job| {
            let field = |name| {
                job.descendants()
                    .find(|node| node.tag_name().name() == name)
                    .and_then(|node| node.text())
            };
            field("JobUri") == Some(job_path)
                && field("JobState") == Some("Completed")
                && field("JobStateReason") == Some("JobCompletedSuccessfully")
                && field("ImagesCompleted")
                    .and_then(|s| s.parse::<usize>().ok())
                    .is_some_and(|count| count >= pages)
        })
}

fn parse_capabilities(xml: &str) -> Result<Capabilities, String> {
    let doc = roxmltree::Document::parse(xml).map_err(|e| format!("设备能力 XML 无效: {e}"))?;
    let name = doc
        .descendants()
        .find(|n| n.tag_name().name() == "MakeAndModel")
        .and_then(|n| n.text())
        .unwrap_or("eSCL 扫描仪")
        .to_owned();
    let adf = doc.descendants().any(|n| {
        matches!(
            n.tag_name().name(),
            "Adf" | "AdfSimplexInputCaps" | "AdfDuplexInputCaps"
        )
    });
    let duplex = doc
        .descendants()
        .any(|n| n.tag_name().name() == "AdfDuplexInputCaps");
    let mut resolutions: Vec<u32> = doc
        .descendants()
        .filter(|n| matches!(n.tag_name().name(), "XResolution" | "Min" | "Max"))
        .filter_map(|n| n.text()?.trim().parse::<u32>().ok())
        .filter(|v| (75..=1200).contains(v))
        .collect();
    resolutions.sort_unstable();
    resolutions.dedup();
    if resolutions.is_empty() {
        resolutions = vec![150, 300];
    }
    Ok(Capabilities {
        name,
        adf,
        duplex,
        resolutions,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn capabilities_detect_adf() {
        let c = parse_capabilities("<ScannerCapabilities><MakeAndModel>HP</MakeAndModel><Adf><AdfDuplexInputCaps/><XResolution>300</XResolution></Adf></ScannerCapabilities>").unwrap();
        assert_eq!(c.name, "HP");
        assert!(c.adf && c.duplex);
        assert_eq!(c.resolutions, vec![300]);
    }
    #[test]
    fn rejects_embedded_credentials() {
        assert!(Scanner::new("http://root:secret@localhost").is_err());
    }
    #[test]
    fn completed_job_409_is_success_only_for_matching_job_and_page_count() {
        let status = "<ScannerStatus><JobInfo><JobUri>/eSCL/ScanJobs/a</JobUri><JobState>Completed</JobState><ImagesCompleted>2</ImagesCompleted><JobStateReasons><JobStateReason>JobCompletedSuccessfully</JobStateReason></JobStateReasons></JobInfo></ScannerStatus>";
        assert!(job_finished_successfully(status, "/eSCL/ScanJobs/a", 2));
        assert!(!job_finished_successfully(status, "/eSCL/ScanJobs/b", 2));
        assert!(!job_finished_successfully(status, "/eSCL/ScanJobs/a", 3));
        assert!(!job_finished_successfully(
            &status.replace("JobCompletedSuccessfully", "JobCanceledByUser"),
            "/eSCL/ScanJobs/a",
            2
        ));
    }
}
