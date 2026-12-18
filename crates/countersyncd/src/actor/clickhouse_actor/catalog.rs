//! Optional, run-scoped named layouts. One synchronous metadata POST can
//! publish several new layouts. Concurrent sample requests wait for its ACK.
use super::{
    column, offset, send_body, string, varuint, Batch, Endpoint, InsertError, MAX_LAYOUT_BYTES,
};
use crate::message::saistats::{SAIStat, SAIStatMetadata, SAIStatRef};
use std::{borrow::Cow, sync::Arc};
use tokio::sync::watch;

const MAX_ENTRIES: usize = 256;
const FIELDS: &str = "Array(Tuple(object_name String, type_name String, stat_name String, type_id UInt32, stat_id UInt32))";
type Status = Option<Result<(), InsertError>>;

// Resolve names only on catalog misses. Use the common SAI adapter so unknown
// and extension IDs have the same spelling as in all other exporters.
fn names(field: &SAIStatMetadata) -> (Cow<'static, str>, Cow<'static, str>) {
    let stat = SAIStat::new(field.object_name.clone(), field.type_id, field.stat_id, 0);
    let view = SAIStatRef::from(&stat);
    (view.type_name_or_id(), view.stat_name_or_id())
}

struct Entry {
    fields: Arc<[SAIStatMetadata]>,
    id: u64,
    ready: watch::Receiver<Status>,
}

#[derive(Default)]
pub(super) struct Catalog {
    entries: Vec<Entry>,
    bytes: usize,
    last_id: u64,
}

impl Catalog {
    pub(super) fn invalidate(&mut self) {
        // Never recycle an ID, even if the outcome of an earlier registration
        // was unknown. A new process also starts with a fresh run UUID.
        self.entries.clear();
        self.bytes = 0;
    }

    fn find(&self, fields: &Arc<[SAIStatMetadata]>) -> Option<&Entry> {
        // At steady state IPFIX reuses its immutable template allocation.
        // A reconstructed but identical layout can reuse the same ID too.
        self.entries
            .iter()
            .find(|e| Arc::ptr_eq(&e.fields, fields))
            .or_else(|| {
                self.entries
                    .iter()
                    .find(|e| e.fields.as_ref() == fields.as_ref())
            })
    }

    pub(super) fn prepare(
        &mut self,
        batch: &Batch,
        source: &str,
        run: &str,
    ) -> Result<Plan, String> {
        let mut plan = Plan::default();
        for lane in &batch.lanes {
            let fields = &lane.metadata;
            if let Some(entry) = self.find(fields) {
                plan.ids.push(entry.id);
                if !matches!(*entry.ready.borrow(), Some(Ok(()))) {
                    plan.waiters.push(entry.ready.clone());
                }
                continue;
            }

            // Bound both the retained metadata and the additional Native body
            // before allocating it. Allow up to ten bytes per string length.
            let cost = fields.iter().try_fold(640usize, |n, f| {
                let (kind, stat) = names(f);
                let per_field = 8 + 30 + kind.len() + stat.len();
                n.checked_add(f.object_name.len())?
                    .checked_add(per_field.max(std::mem::size_of::<SAIStatMetadata>()))
            });
            let cost = cost
                .filter(|&n| n <= MAX_LAYOUT_BYTES - plan.budget)
                .ok_or("ClickHouse new layouts exceed 16 MiB in one batch")?;
            plan.budget += cost;
            if self.entries.len() == MAX_ENTRIES || self.bytes + cost > MAX_LAYOUT_BYTES {
                self.invalidate();
            }
            self.last_id = self.last_id.checked_add(1).ok_or("layout ID exhausted")?;
            let id = self.last_id;
            let post = plan.post.get_or_insert_with(|| Registration {
                run: run.to_owned(),
                first: id,
                count: 0,
                body: Vec::new(),
                done: watch::channel(None).0,
            });
            post.append(source, id, fields);
            plan.ids.push(id);
            self.bytes += cost;
            self.entries.push(Entry {
                id,
                fields: fields.clone(),
                ready: post.done.subscribe(),
            });
        }
        Ok(plan)
    }
}

struct Registration {
    run: String,
    first: u64,
    count: usize,
    body: Vec<u8>,
    done: watch::Sender<Status>,
}

impl Registration {
    fn append(&mut self, source: &str, id: u64, fields: &[SAIStatMetadata]) {
        let b = &mut self.body;
        varuint(b, 4);
        varuint(b, 1);
        column(b, "source", "String");
        string(b, source);
        column(b, "run_id", "String");
        string(b, &self.run);
        column(b, "layout_id", "UInt64");
        b.extend_from_slice(&id.to_le_bytes());
        column(b, "fields", FIELDS);
        offset(b, fields.len());
        // Native Tuples are columnar. Position, not a name or a stat ID,
        // identifies a particular series within the ordered array.
        for f in fields {
            string(b, &f.object_name);
        }
        for f in fields {
            string(b, &names(f).0);
        }
        for f in fields {
            string(b, &names(f).1);
        }
        for f in fields {
            b.extend_from_slice(&f.type_id.to_le_bytes());
        }
        for f in fields {
            b.extend_from_slice(&f.stat_id.to_le_bytes());
        }
        self.count += 1;
    }

    async fn publish(self, endpoint: &Endpoint) -> Result<(), InsertError> {
        let url = endpoint.layout_url.as_ref().expect("layout mode");
        let size = self.body.len();
        let result = send_body(endpoint, url, vec![self.body.into()], size, false)
            .await
            .map(|_| {
                log::info!(
                    "ClickHouse layout ACK run={} first_layout_id={} layouts={} layout_bytes={}",
                    self.run,
                    self.first,
                    self.count,
                    size
                );
            })
            .map_err(|error| match error {
                // The catalog POST may have committed, but none of its
                // dependent *samples* has been handed to HTTP yet.
                InsertError::Unavailable(e) | InsertError::NotSent(e) => {
                    InsertError::NotSent(format!("ClickHouse layout registration: {e}"))
                }
                InsertError::Fatal(e) => InsertError::Fatal(e),
            });
        drop(self.done.send_replace(Some(result.clone())));
        result
    }
}

#[derive(Default)]
pub(super) struct Plan {
    pub(super) ids: Vec<u64>,
    budget: usize,
    post: Option<Registration>,
    waiters: Vec<watch::Receiver<Status>>,
}

impl Plan {
    pub(super) async fn ensure(self, endpoint: &Endpoint) -> Result<(), InsertError> {
        // Publish before waiting, including when a layout occurs twice in our
        // own batch. A watch receiver retains the result after the task exits.
        if let Some(post) = self.post {
            post.publish(endpoint).await?;
        }
        for mut waiter in self.waiters {
            let result = waiter
                .wait_for(Option::is_some)
                .await
                .map_err(|_| InsertError::NotSent("layout registration cancelled".into()))?;
            result.as_ref().expect("completed registration").clone()?;
        }
        Ok(())
    }
}
