use anyhow::{Context, Result, ensure};
use safetensors::tensor::Metadata;
use std::{
    fs::File,
    io::{BufReader, Read, Seek},
    path::Path,
};
use xn::quantized::GgmlDType;

const HEADER_LIMIT: u64 = 8 * 1024 * 1024;

fn number<const N: usize>(file: &mut impl Read) -> Result<[u8; N]> {
    let mut bytes = [0; N];
    file.read_exact(&mut bytes)?;
    Ok(bytes)
}

pub fn safetensors(path: &Path) -> Result<()> {
    let mut file = File::open(path)?;
    let len = file.metadata()?.len();
    let size = u64::from_le_bytes(number(&mut file)?);
    ensure!(
        size <= HEADER_LIMIT && size + 8 < len,
        "Invalid Safetensors header size"
    );
    let mut header = vec![0; size as usize];
    file.read_exact(&mut header)?;
    let metadata: Metadata = serde_json::from_slice(&header)?;
    ensure!(
        metadata.data_len() as u64 == len - size - 8,
        "Invalid Safetensors data length"
    );
    Ok(())
}

struct GgufHeader {
    file: BufReader<File>,
    end: u64,
    v1: bool,
}

impl GgufHeader {
    fn u32(&mut self) -> Result<u32> {
        Ok(u32::from_le_bytes(number(&mut self.file)?))
    }

    fn u64(&mut self) -> Result<u64> {
        Ok(u64::from_le_bytes(number(&mut self.file)?))
    }

    fn count(&mut self) -> Result<u64> {
        if self.v1 {
            Ok(self.u32()?.into())
        } else {
            self.u64()
        }
    }

    fn skip(&mut self, size: u64) -> Result<()> {
        let start = self.file.stream_position()?;
        ensure!(
            size <= self.end.saturating_sub(start),
            "Truncated GGUF header"
        );
        self.file.seek_relative(size as i64)?;
        Ok(())
    }

    fn value(&mut self, kind: u32, depth: u8) -> Result<()> {
        const WIDTHS: [u64; 13] = [1, 1, 2, 2, 4, 4, 4, 1, 0, 0, 8, 8, 8];
        let width = *WIDTHS
            .get(kind as usize)
            .context("Unknown GGUF metadata type")?;
        match kind {
            8 => {
                let size = self.count()?;
                self.skip(size)?;
            }
            9 => {
                ensure!(depth < 8, "Nested GGUF metadata exceeds the depth limit");
                let element = self.u32()?;
                let count = self.count()?;
                ensure!(count <= self.end, "Invalid GGUF array size");
                if let Some(&size) = WIDTHS.get(element as usize).filter(|&&size| size != 0) {
                    self.skip(count * size)?;
                } else {
                    for _ in 0..count {
                        self.value(element, depth + 1)?;
                    }
                }
            }
            _ => self.skip(width)?,
        }
        Ok(())
    }
}

pub fn gguf(path: &Path) -> Result<()> {
    let file = File::open(path)?;
    let len = file.metadata()?.len();
    let mut header = GgufHeader {
        file: BufReader::new(file),
        end: len.min(HEADER_LIMIT),
        v1: false,
    };
    ensure!(
        &number::<4>(&mut header.file)? == b"GGUF",
        "Invalid GGUF signature"
    );
    let version = header.u32()?;
    ensure!((1..=3).contains(&version), "Unsupported GGUF version");
    header.v1 = version == 1;
    let tensors = header.count()?;
    let metadata = header.count()?;
    ensure!(
        (1..=8192).contains(&tensors) && metadata <= 4096,
        "Invalid GGUF entry count"
    );
    let mut alignment = 32;
    for _ in 0..metadata {
        let size = header.count()?;
        let is_alignment = if size == 17 {
            &number::<17>(&mut header.file)? == b"general.alignment"
        } else {
            header.skip(size)?;
            false
        };
        let kind = header.u32()?;
        if is_alignment {
            ensure!(kind == 4, "Invalid GGUF alignment type");
            alignment = u64::from(header.u32()?);
            ensure!(
                alignment.is_power_of_two() && alignment <= HEADER_LIMIT,
                "Invalid GGUF alignment"
            );
        } else {
            header.value(kind, 0)?;
        }
    }

    use GgmlDType::*;
    let mut ranges = Vec::with_capacity(tensors as usize);
    for _ in 0..tensors {
        let name_size = header.count()?;
        ensure!(name_size != 0, "Empty GGUF tensor name");
        header.skip(name_size)?;
        let dims = header.u32()?;
        ensure!(dims <= 4, "Invalid GGUF tensor dimensions");
        let mut elements = 1u64;
        for _ in 0..dims {
            let dimension = header.count()?;
            elements = elements
                .checked_mul(dimension)
                .context("GGUF tensor size overflow")?;
        }
        let dtype = match header.u32()? {
            0 => F32,
            1 => F16,
            2 => Q4_0,
            3 => Q4_1,
            6 => Q5_0,
            7 => Q5_1,
            8 => Q8_0,
            9 => Q8_1,
            10 => Q2K,
            11 => Q3K,
            12 => Q4K,
            13 => Q5K,
            14 => Q6K,
            15 => Q8K,
            30 => BF16,
            _ => anyhow::bail!("Unsupported GGUF tensor type"),
        };
        let block = dtype.block_size() as u64;
        ensure!(
            elements > 0 && elements.is_multiple_of(block),
            "Invalid GGUF tensor shape"
        );
        let size = (elements / block)
            .checked_mul(dtype.type_size() as u64)
            .context("GGUF tensor size overflow")?;
        let offset = header.u64()?;
        ensure!(offset.is_multiple_of(alignment), "Misaligned GGUF tensor");
        ranges.push((
            offset,
            offset
                .checked_add(size)
                .context("GGUF tensor offset overflow")?,
        ));
    }
    let position = header.file.stream_position()?;
    ensure!(position <= header.end, "GGUF header exceeds the size limit");
    let data_start = position.next_multiple_of(alignment);
    ensure!(data_start < len, "Missing GGUF tensor data");
    ranges.sort_unstable();
    let mut previous_end = 0;
    for (start, end) in ranges {
        ensure!(
            start >= previous_end && end <= len - data_start,
            "Overlapping or truncated GGUF tensor data"
        );
        previous_end = end;
    }
    Ok(())
}
