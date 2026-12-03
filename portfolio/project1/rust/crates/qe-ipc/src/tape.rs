use crate::abi::{FeedMode, MarketEvent, ABI_VERSION};
use core::mem::{align_of, offset_of, size_of};
use core::ptr::{self, NonNull};
use std::fs::File;
use std::io::{self, BufWriter, Seek, SeekFrom, Write};
use std::os::unix::io::AsRawFd;
use std::path::Path;

pub const TAPE_MAGIC: u64 = 0x5145_5F54_4150_4531; // "QE_TAPE1"

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy)]
pub struct TapeFileHeader {
    pub magic: u64,
    pub abi_version: u32,
    pub element_size: u32,
    pub event_count: u64,
    pub exchange_id: u16,
    pub feed_mode: u8,
    pub _pad0: [u8; 5],
    pub _reserved: [u8; 32],
}

const _: () = {
    assert!(size_of::<TapeFileHeader>() == 64);
    assert!(align_of::<TapeFileHeader>() == 64);
    assert!(offset_of!(TapeFileHeader, magic) == 0);
    assert!(offset_of!(TapeFileHeader, abi_version) == 8);
    assert!(offset_of!(TapeFileHeader, element_size) == 12);
    assert!(offset_of!(TapeFileHeader, event_count) == 16);
    assert!(offset_of!(TapeFileHeader, exchange_id) == 24);
    assert!(offset_of!(TapeFileHeader, feed_mode) == 26);
};

pub struct TapeWriter {
    writer: BufWriter<File>,
    header: TapeFileHeader,
    finished: bool,
}

impl TapeWriter {
    pub fn create<P: AsRef<Path>>(
        path: P,
        exchange_id: u16,
        feed_mode: FeedMode,
    ) -> io::Result<Self> {
        let file = File::create(path)?;
        let mut writer = BufWriter::with_capacity(64 * 1024, file);
        let header = TapeFileHeader {
            magic: TAPE_MAGIC,
            abi_version: ABI_VERSION,
            element_size: size_of::<MarketEvent>() as u32,
            event_count: 0,
            exchange_id,
            feed_mode: feed_mode as u8,
            _pad0: [0; 5],
            _reserved: [0; 32],
        };
        let hdr_bytes = unsafe {
            core::slice::from_raw_parts(
                &header as *const TapeFileHeader as *const u8,
                size_of::<TapeFileHeader>(),
            )
        };
        writer.write_all(hdr_bytes)?;
        Ok(Self {
            writer,
            header,
            finished: false,
        })
    }

    #[inline]
    pub fn write_event(&mut self, ev: &MarketEvent) -> io::Result<()> {
        let bytes = unsafe {
            core::slice::from_raw_parts(
                ev as *const MarketEvent as *const u8,
                size_of::<MarketEvent>(),
            )
        };
        self.writer.write_all(bytes)?;
        self.header.event_count += 1;
        Ok(())
    }

    pub fn finish(&mut self) -> io::Result<()> {
        if self.finished {
            return Ok(());
        }
        self.writer.flush()?;
        self.writer.seek(SeekFrom::Start(0))?;
        let hdr_bytes = unsafe {
            core::slice::from_raw_parts(
                &self.header as *const TapeFileHeader as *const u8,
                size_of::<TapeFileHeader>(),
            )
        };
        self.writer.write_all(hdr_bytes)?;
        self.writer.flush()?;
        self.finished = true;
        Ok(())
    }

    pub fn event_count(&self) -> u64 {
        self.header.event_count
    }
}

impl Drop for TapeWriter {
    fn drop(&mut self) {
        let _ = self.finish();
    }
}

pub struct TapeReader {
    base: NonNull<u8>,
    file_size: usize,
    header: TapeFileHeader,
}

unsafe impl Send for TapeReader {}

impl TapeReader {
    pub fn open<P: AsRef<Path>>(path: P) -> io::Result<Self> {
        let file = File::open(path)?;
        let file_size = file.metadata()?.len() as usize;
        if file_size < size_of::<TapeFileHeader>() {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "truncated tape file",
            ));
        }

        let raw = unsafe {
            libc::mmap(
                ptr::null_mut(),
                file_size,
                libc::PROT_READ,
                libc::MAP_PRIVATE | libc::MAP_POPULATE,
                file.as_raw_fd(),
                0,
            )
        };
        if raw == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }

        unsafe {
            libc::madvise(raw, file_size, libc::MADV_SEQUENTIAL);
        }

        let header = unsafe { ptr::read(raw as *const TapeFileHeader) };
        if header.magic != TAPE_MAGIC
            || header.abi_version != ABI_VERSION
            || header.element_size != size_of::<MarketEvent>() as u32
        {
            unsafe { libc::munmap(raw, file_size) };
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "tape ABI header mismatch",
            ));
        }

        let expected = size_of::<TapeFileHeader>()
            .checked_add(
                (header.event_count as usize)
                    .checked_mul(size_of::<MarketEvent>())
                    .ok_or(io::ErrorKind::InvalidData)?,
            )
            .ok_or(io::ErrorKind::InvalidData)?;
        if file_size != expected {
            unsafe { libc::munmap(raw, file_size) };
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "tape file size mismatch",
            ));
        }

        Ok(Self {
            base: unsafe { NonNull::new_unchecked(raw as *mut u8) },
            file_size,
            header,
        })
    }

    pub fn header(&self) -> &TapeFileHeader {
        &self.header
    }

    pub fn events(&self) -> &[MarketEvent] {
        if self.header.event_count == 0 {
            return &[];
        }
        unsafe {
            let ptr = self.base.as_ptr().add(size_of::<TapeFileHeader>()) as *const MarketEvent;
            core::slice::from_raw_parts(ptr, self.header.event_count as usize)
        }
    }
}

impl Drop for TapeReader {
    fn drop(&mut self) {
        unsafe {
            libc::munmap(self.base.as_ptr() as *mut libc::c_void, self.file_size);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::abi::{event_flags, EventType, Side, FIXED_POINT_SCALE};

    #[test]
    fn roundtrip_tape_writer_and_mmap_reader() {
        let path = format!("/tmp/qe_rust_tape_test_{}.bin", unsafe { libc::getpid() });
        {
            let mut w = TapeWriter::create(&path, 2, FeedMode::L2Mbp).unwrap();
            for i in 0..10u64 {
                let ev = MarketEvent {
                    exchange_ts: 1_000 + i,
                    local_ts: 2_000 + i,
                    seq_num: i + 1,
                    order_id: 0,
                    price: 90_000 * FIXED_POINT_SCALE + (i as i64),
                    qty: FIXED_POINT_SCALE,
                    instrument_id: 1,
                    exchange_id: 2,
                    flags: event_flags::END_OF_PACKET,
                    event_type: EventType::LevelUpdate as u8,
                    side: Side::Bid as u8,
                    _reserved: [0; 6],
                };
                w.write_event(&ev).unwrap();
            }
            w.finish().unwrap();
        }

        let r = TapeReader::open(&path).unwrap();
        assert_eq!(r.header().event_count, 10);
        assert_eq!(r.header().exchange_id, 2);
        assert_eq!(r.events().len(), 10);
        assert_eq!(r.events()[9].seq_num, 10);
        assert_eq!(r.events()[9].price, 90_000 * FIXED_POINT_SCALE + 9);
        let _ = std::fs::remove_file(&path);
    }
}

