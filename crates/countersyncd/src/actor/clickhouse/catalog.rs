//! Names of the switch and of the fields of each record layout. `layout_table` receives
//! them once, before the first samples that refer to them by ID.
use super::{
    native::{column, string, uint64, varuint},
    samples::{address, Fields},
    Endpoint, InsertError,
};
use crate::message::saistats::{SAIStat, SAIStatMetadata, SAIStatRef};
use std::{collections::HashMap, io, sync::Arc};
use tokio::sync::OnceCell;

const FIELDS_TYPE: &str = "Array(Tuple(object_name String, type_name String, stat_name String, type_id UInt32, stat_id UInt32))";

/// Layouts that first appeared in the same INSERT, and are published together.
pub(super) struct Registration {
    layouts: usize,
    body: Vec<u8>,
    result: OnceCell<Result<(), InsertError>>,
}

impl Registration {
    /// The first caller publishes the layouts, and every caller gets its result.
    pub(super) async fn publish(&self, endpoint: &Endpoint) -> Result<(), InsertError> {
        let insert = || async {
            let body = self.body.clone();
            endpoint.insert(&endpoint.layouts, body).await?;
            log::info!("ClickHouse layout ACK layouts={}", self.layouts);
            Ok(())
        };
        self.result.get_or_init(insert).await.clone()
    }
}

struct Layout {
    /// Also keeps their address from being used again.
    fields: Fields,
    id: u64,
    registration: Arc<Registration>,
}

pub(super) struct Catalog {
    /// The first two columns of every block: `source` and `run_id`.
    switch: Vec<u8>,
    /// By the address of their fields.
    layouts: HashMap<usize, Layout>,
    last_id: u64,
}

impl Catalog {
    pub(super) fn new(source: &str, run_column: &[u8]) -> Self {
        let mut switch = Vec::new();
        column(&mut switch, "source", "String");
        string(&mut switch, source);
        switch.extend_from_slice(run_column);
        Self {
            switch,
            layouts: HashMap::new(),
            last_id: 0,
        }
    }

    /// Register everything again under new IDs, because the outcome of an earlier
    /// registration may be unknown.
    pub(super) fn clear(&mut self) {
        self.layouts.clear();
    }

    /// The ID of every layout, and the registration that its samples have to wait for.
    pub(super) fn resolve(
        &mut self,
        layouts: &[Fields],
        level: i32,
    ) -> io::Result<Vec<(u64, Arc<Registration>)>> {
        // Forget layouts whose template and samples are gone.
        self.layouts
            .retain(|_, layout| Arc::strong_count(&layout.fields) > 1);
        let mut added = Vec::new();
        let mut body = Vec::new();
        for fields in layouts {
            if !self.layouts.contains_key(&address(fields)) {
                self.last_id += 1;
                added.push((self.last_id, Arc::clone(fields)));
                encode(&mut body, &self.switch, self.last_id, fields);
            }
        }
        if !added.is_empty() {
            let registration = Arc::new(Registration {
                layouts: added.len(),
                body: zstd::bulk::compress(&body, level)?,
                result: OnceCell::new(),
            });
            for (id, fields) in added {
                let layout = Layout {
                    fields,
                    id,
                    registration: Arc::clone(&registration),
                };
                self.layouts.insert(address(&layout.fields), layout);
            }
        }
        let resolved = layouts.iter().map(|fields| {
            let layout = &self.layouts[&address(fields)];
            (layout.id, Arc::clone(&layout.registration))
        });
        Ok(resolved.collect())
    }
}

fn encode(out: &mut Vec<u8>, switch: &[u8], id: u64, fields: &[SAIStatMetadata]) {
    varuint(out, 4);
    varuint(out, 1);
    out.extend_from_slice(switch);
    column(out, "layout_id", "UInt64");
    uint64(out, id);
    column(out, "fields", FIELDS_TYPE);
    uint64(out, fields.len() as u64);
    // Use the names of the other exporters. A Native tuple is stored by column.
    let stats: Vec<_> = fields
        .iter()
        .map(|f| SAIStat::new(Arc::clone(&f.object_name), f.type_id, f.stat_id, 0))
        .collect();
    for stat in &stats {
        string(out, &stat.object_name);
    }
    for stat in &stats {
        string(out, &SAIStatRef::from(stat).type_name_or_id());
    }
    for stat in &stats {
        string(out, &SAIStatRef::from(stat).stat_name_or_id());
    }
    for stat in &stats {
        out.extend_from_slice(&stat.type_id.to_le_bytes());
    }
    for stat in &stats {
        out.extend_from_slice(&stat.stat_id.to_le_bytes());
    }
}

#[cfg(test)]
mod tests {
    use super::{super::native::Reader, *};

    #[test]
    fn layouts_keep_their_id_while_their_template_exists() {
        let layout = |name: &str| -> Arc<[SAIStatMetadata]> {
            [
                SAIStatMetadata::new(name, 1, 0),
                SAIStatMetadata::new(name, 21, 99),
            ]
            .into()
        };
        let mut catalog = Catalog::new("switch", b"");
        let (a, b) = (layout("a"), layout("b"));
        let first = catalog.resolve(&[a.clone(), b.clone()], 1).unwrap();
        assert_eq!([first[0].0, first[1].0], [1, 2]);
        let native = zstd::decode_all(first[0].1.body.as_slice()).unwrap();
        let mut native = Reader(&native);
        for (id, name) in [(1, "a"), (2, "b")] {
            assert_eq!((native.varuint(), native.varuint()), (4, 1));
            native.expect_column("source", "String");
            assert_eq!(native.string(), "switch");
            native.expect_column("layout_id", "UInt64");
            assert_eq!(native.uint64(), id);
            native.expect_column("fields", FIELDS_TYPE);
            assert_eq!(native.uint64(), 2);
            assert_eq!([native.string(), native.string()], [name, name]);
            assert_eq!(native.string(), "SAI_OBJECT_TYPE_PORT");
            assert_eq!(native.string(), "SAI_OBJECT_TYPE_QUEUE");
            assert_eq!(native.string(), "SAI_PORT_STAT_IF_IN_OCTETS");
            assert_eq!(native.string(), "UNKNOWN_SAI_STAT_TYPE_21_ID_99");
            assert_eq!([native.uint32(), native.uint32()], [1, 21]);
            assert_eq!([native.uint32(), native.uint32()], [0, 99]);
        }
        assert!(native.0.is_empty());

        // Only the new layout is in the next registration, and unused ones are dropped.
        drop(a);
        let c = layout("c");
        let next = catalog.resolve(&[c, b.clone()], 1).unwrap();
        assert_eq!([next[0].0, next[1].0], [3, 2]);
        assert_eq!((next[0].1.layouts, catalog.layouts.len()), (1, 2));
        catalog.clear();
        assert_eq!(catalog.resolve(&[b], 1).unwrap()[0].0, 4);
    }
}
