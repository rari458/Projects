use std::collections::HashMap;

pub struct SymbolMap {
    map: HashMap<Box<[u8]>, u32>,
}

impl SymbolMap {
    pub fn new(entries: &[(&str, u32)]) -> Self {
        let mut map = HashMap::with_capacity(entries.len() * 2);
        for &(sym, id) in entries {
            map.insert(sym.as_bytes().into(), id);
        }
        Self { map }
    }

    #[inline(always)]
    pub fn lookup(&self, symbol: &str) -> Option<u32> {
        self.map.get(symbol.as_bytes()).copied()
    }
}