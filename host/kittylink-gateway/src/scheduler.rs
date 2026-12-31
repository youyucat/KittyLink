use std::collections::VecDeque;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TrafficClass {
    Interactive,
    Bulk,
}

#[derive(Debug)]
pub struct FairQueue<T> {
    interactive: VecDeque<T>,
    bulk: VecDeque<T>,
    interactive_burst: usize,
    interactive_streak: usize,
}

impl<T> FairQueue<T> {
    pub fn new(interactive_burst: usize) -> Self {
        Self {
            interactive: VecDeque::new(),
            bulk: VecDeque::new(),
            interactive_burst: interactive_burst.max(1),
            interactive_streak: 0,
        }
    }

    pub fn push(&mut self, class: TrafficClass, item: T) {
        match class {
            TrafficClass::Interactive => self.interactive.push_back(item),
            TrafficClass::Bulk => self.bulk.push_back(item),
        }
    }

    pub fn is_empty(&self) -> bool {
        self.interactive.is_empty() && self.bulk.is_empty()
    }

    pub fn interactive_len(&self) -> usize {
        self.interactive.len()
    }

    pub fn bulk_len(&self) -> usize {
        self.bulk.len()
    }

    pub fn len(&self) -> usize {
        self.interactive.len() + self.bulk.len()
    }

    pub fn set_interactive_burst(&mut self, interactive_burst: usize) {
        self.interactive_burst = interactive_burst.max(1);
        self.interactive_streak = self.interactive_streak.min(self.interactive_burst - 1);
    }

    /// Remove up to `limit` queued entries matching `predicate`, preserving relative order in
    /// each traffic class. This is used to coalesce same-slot DAP packets into one USB/radio
    /// pipeline burst without moving a different slot or control operation ahead of it.
    pub fn take_matching<F>(&mut self, limit: usize, predicate: F) -> Vec<T>
    where
        F: Fn(&T) -> bool,
    {
        let mut out = Vec::with_capacity(limit.min(self.len()));
        while out.len() < limit {
            if let Some(index) = self.interactive.iter().position(&predicate) {
                out.push(
                    self.interactive
                        .remove(index)
                        .expect("matched interactive entry"),
                );
            } else if let Some(index) = self.bulk.iter().position(&predicate) {
                out.push(self.bulk.remove(index).expect("matched bulk entry"));
            } else {
                break;
            }
        }
        out
    }

    pub fn pop(&mut self) -> Option<T> {
        if self.bulk.is_empty() {
            self.interactive_streak = 0;
            return self.interactive.pop_front();
        }
        if self.interactive.is_empty() {
            self.interactive_streak = 0;
            return self.bulk.pop_front();
        }
        if self.interactive_streak >= self.interactive_burst {
            self.interactive_streak = 0;
            self.bulk.pop_front()
        } else {
            self.interactive_streak += 1;
            self.interactive.pop_front()
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bulk_cannot_starve_under_interactive_load() {
        let mut queue = FairQueue::new(3);
        for value in 0..6 {
            queue.push(TrafficClass::Interactive, value);
        }
        queue.push(TrafficClass::Bulk, 100);
        let mut order = Vec::new();
        while let Some(value) = queue.pop() {
            order.push(value);
        }
        assert_eq!(order, [0, 1, 2, 100, 3, 4, 5]);
    }

    #[test]
    fn take_matching_removes_only_the_requested_slot_in_order() {
        let mut queue = FairQueue::new(4);
        for (class, value) in [
            (TrafficClass::Bulk, (2u8, 1u8)),
            (TrafficClass::Interactive, (3, 9)),
            (TrafficClass::Bulk, (2, 2)),
            (TrafficClass::Interactive, (2, 3)),
            (TrafficClass::Interactive, (4, 7)),
        ] {
            queue.push(class, value);
        }
        queue.pop();
        let taken = queue.take_matching(2, |(slot, _)| *slot == 2);
        assert_eq!(taken, vec![(2, 3), (2, 1)]);
        assert_eq!(queue.pop(), Some((4, 7)));
        assert_eq!(queue.pop(), Some((2, 2)));
    }
}
