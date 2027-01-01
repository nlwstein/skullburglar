//! LZO1X decompression with every read and write checked: a damaged game file gives an error, never a panic.
//! (The `lzokay-native` crate indexes before the start of its output on bad input, which killed the game: its format
//! handling is what this follows, and the tests compare the two on good data.)

use anyhow::{Result, anyhow, bail};

struct Stream<'a> {
    src: &'a [u8],
    at: usize,
    out: &'a mut [u8],
    /// Bytes of `out` written so far.
    len: usize,
}

impl<'a> Stream<'a> {
    fn take(&mut self, n: usize) -> Result<&'a [u8]> {
        let src: &'a [u8] = self.src;
        let s = self.at.checked_add(n).and_then(|end| src.get(self.at..end)).ok_or_else(|| anyhow!("lzo: input ends early"))?;
        self.at += n;
        Ok(s)
    }

    fn byte(&mut self) -> Result<usize> {
        Ok(self.take(1)?[0] as usize)
    }

    fn le16(&mut self) -> Result<usize> {
        let b = self.take(2)?;
        Ok(u16::from_le_bytes([b[0], b[1]]) as usize)
    }

    /// A long length: every zero byte adds 255, the first other byte ends it.
    fn long(&mut self, base: usize) -> Result<usize> {
        let mut n = base;
        loop {
            let b = self.byte()?;
            if b != 0 {
                return Ok(n.saturating_add(b));
            }
            n = n.saturating_add(255);
        }
    }

    /// `n` bytes copied from the input.
    fn literals(&mut self, n: usize) -> Result<()> {
        let s = self.take(n)?;
        let end = self.len + n;
        let room = self.out.len();
        self.out.get_mut(self.len..end).ok_or_else(|| anyhow!("lzo: output longer than {room}"))?.copy_from_slice(s);
        self.len = end;
        Ok(())
    }

    /// `n` bytes repeated from `dist` back in the output; the two may overlap.
    fn repeat(&mut self, dist: usize, n: usize) -> Result<()> {
        if dist == 0 || dist > self.len {
            bail!("lzo: match {dist} bytes back with {} written", self.len);
        }
        if n > self.out.len() - self.len {
            bail!("lzo: output longer than {}", self.out.len());
        }
        let from = self.len - dist;
        let mut done = 0;
        // Each pass doubles what can be copied at once: the output from `from` repeats every `dist` bytes.
        while done < n {
            let step = (n - done).min(dist + done);
            self.out.copy_within(from..from + step, self.len + done);
            done += step;
        }
        self.len += n;
        Ok(())
    }
}

/// Decompresses the LZO1X stream `src` into exactly `out.len()` bytes.
pub fn decompress(src: &[u8], out: &mut [u8]) -> Result<()> {
    let mut s = Stream { src, at: 0, out, len: 0 };
    // How many literals followed the last instruction (4: a long run); it changes what codes 0..15 mean.
    let mut state = 0;
    let first = *src.first().ok_or_else(|| anyhow!("lzo: no input"))? as usize;
    if first >= 18 {
        s.at = 1;
        s.literals(first - 17)?;
        state = if first >= 22 { 4 } else { first - 17 };
    }
    loop {
        let inst = s.byte()?;
        let (dist, len, next) = if inst >= 64 {
            let high = s.byte()?;
            ((high << 3) + ((inst >> 2) & 7) + 1, (inst >> 5) + 1, inst & 3)
        } else if inst >= 32 {
            let mut len = (inst & 31) + 2;
            if len == 2 {
                len = s.long(2 + 31)?;
            }
            let v = s.le16()?;
            ((v >> 2) + 1, len, v & 3)
        } else if inst >= 16 {
            let mut len = (inst & 7) + 2;
            if len == 2 {
                len = s.long(2 + 7)?;
            }
            let v = s.le16()?;
            let dist = ((inst & 8) << 11) + (v >> 2);
            if dist == 0 {
                // End of stream.
                if len != 3 || s.len != s.out.len() {
                    bail!("lzo: stream ends at {} of {}", s.len, s.out.len());
                }
                return Ok(());
            }
            (dist + 16384, len, v & 3)
        } else if state == 0 {
            let len = if inst == 0 { s.long(3 + 15)? } else { inst + 3 };
            s.literals(len)?;
            state = 4;
            continue;
        } else {
            let high = s.byte()?;
            let near = (inst >> 2) + (high << 2) + 1;
            if state == 4 { (near + 2048, 3, inst & 3) } else { (near, 2, inst & 3) }
        };
        s.repeat(dist, len)?;
        s.literals(next)?;
        state = next;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    pub(crate) fn noise(seed: u64) -> impl FnMut() -> u64 {
        let mut s = seed.wrapping_mul(0x9E3779B97F4A7C15) | 1;
        move || {
            s ^= s << 13;
            s ^= s >> 7;
            s ^= s << 17;
            s
        }
    }

    /// Made-up data with runs, repeats near and far, and noise: every kind of instruction.
    fn sample(seed: u64, n: usize) -> Vec<u8> {
        let mut r = noise(seed);
        let mut d = Vec::with_capacity(n);
        while d.len() < n {
            match r() % 5 {
                0 => d.extend((0..r() % 40).map(|_| r() as u8)),
                1 => d.extend(std::iter::repeat_n(r() as u8, (r() % 600) as usize)),
                2 => d.extend((0..r() % 1000).map(|_| r() as u8)),
                _ if d.len() > 4 => {
                    let back = 1 + (r() as usize % d.len().min(48_000));
                    for _ in 0..2 + r() % 90 {
                        d.push(d[d.len() - back]);
                    }
                }
                _ => d.push(0),
            }
        }
        d.truncate(n);
        d
    }

    #[test]
    fn matches_the_old_decoder_on_good_data() {
        for seed in 0..300 {
            let plain = sample(seed, 1 + (seed as usize * 977) % 150_000);
            let packed = lzokay_native::compress(&plain).unwrap();
            let mut out = vec![0; plain.len()];
            decompress(&packed, &mut out).unwrap_or_else(|e| panic!("seed {seed}: {e:#}"));
            assert!(out == plain, "seed {seed}");
        }
    }

    #[test]
    fn damaged_input_is_an_error_or_fills_the_output() {
        let plain = sample(7, 70_000);
        let good = lzokay_native::compress(&plain).unwrap();
        let mut r = noise(99);
        let mut out = vec![0; plain.len()];
        for case in 0..20_000 {
            let mut d = good.clone();
            match case % 4 {
                0 => {
                    let at = r() as usize % d.len();
                    d[at] ^= 1 << (r() % 8);
                }
                1 => d.truncate(r() as usize % d.len()),
                2 => {
                    let at = r() as usize % d.len();
                    let end = (at + 1 + r() as usize % 512).min(d.len());
                    d[at..end].iter_mut().for_each(|b| *b = if case % 8 == 2 { 0 } else { r() as u8 });
                }
                _ => d = (0..r() % 300).map(|_| r() as u8).collect(),
            }
            let _ = decompress(&d, &mut out);
        }
        assert!(decompress(&good, &mut out[..100]).is_err(), "output too small");
        assert!(decompress(&good, &mut vec![0; plain.len() + 1]).is_err(), "output too big");
    }
}
