use std::collections::VecDeque;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TrafficClass {
    Interactive,
    Bulk,
}

pub fn classify_dap(request: &[u8]) -> TrafficClass {
    if request.first() == Some(&0x06) && request.len() > 6 {
        TrafficClass::Bulk
    } else {
        TrafficClass::Interactive
    }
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
    fn block_transfer_is_bulk_class() {
        assert_eq!(classify_dap(&[0x06, 0, 1, 2, 0, 0, 1, 2]), TrafficClass::Bulk);
        assert_eq!(classify_dap(&[0x05, 0, 1]), TrafficClass::Interactive);
    }
}
