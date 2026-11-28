use std::collections::{BTreeSet, HashMap, HashSet, VecDeque};

use crate::ast::{Guard, Operand, Stmt};

#[derive(Debug, Clone)]
pub enum Node {
    Stmt(Stmt),
    Return,
    Break,
    Continue,
    SetBb(usize),
    If {
        pred_reg: String,
        negated: bool,
        then_body: Vec<Node>,
    },
    IfElse {
        pred_reg: String,
        negated: bool,
        then_body: Vec<Node>,
        else_body: Vec<Node>,
    },
    DoWhile {
        body: Vec<Node>,
        pred_reg: String,
        negated: bool,
    },
    IfBb {
        scope_id: usize,
        targets: Vec<usize>,
        always_run: bool,
        body: Vec<Node>,
    },
    Loop {
        body: Vec<Node>,
    },
    SwitchLoop {
        blocks: Vec<BasicBlock>,
        block_ids: HashSet<usize>,
        exit_targets: Vec<usize>,
    },
}

#[derive(Debug, Clone)]
pub enum TermKind {
    Return,
    Branch(usize),
    CondBranch {
        pred_reg: String,
        negated: bool,
        t_target: usize,
        f_target: usize,
    },
}

#[derive(Debug, Clone)]
pub struct BasicBlock {
    pub id: usize,
    pub body: Vec<Node>,
    pub term: TermKind,
}

#[derive(Debug, Clone)]
pub struct FunctionCfg {
    pub nodes: Vec<Node>,
    pub needs_bb: bool,
}

fn is_uncond_branch_or_exit(stmt: &Stmt) -> Option<Option<String>> {
    match stmt {
        Stmt::Instr { guard: None, opcode, operands, .. } => {
            if opcode == "bra" {
                if let Some(Operand::Symbol(lbl, 0)) = operands.first() {
                    return Some(Some(lbl.clone()));
                }
            } else if opcode == "ret" || opcode == "exit" {
                return Some(None);
            }
            None
        }
        _ => None,
    }
}

fn is_cond_branch(stmt: &Stmt) -> Option<(Guard, String)> {
    if let Stmt::Instr { guard: Some(g), opcode, operands, .. } = stmt {
        if opcode == "bra" {
            if let Some(Operand::Symbol(lbl, 0)) = operands.first() {
                return Some((g.clone(), lbl.clone()));
            }
        }
    }
    None
}

fn term_succs(term: &TermKind) -> Vec<usize> {
    match term {
        TermKind::Return => Vec::new(),
        TermKind::Branch(t) => vec![*t],
        TermKind::CondBranch { t_target, f_target, .. } => {
            if t_target == f_target {
                vec![*t_target]
            } else {
                vec![*t_target, *f_target]
            }
        }
    }
}

fn remap_block_ids(blocks: &mut Vec<BasicBlock>) {
    let n = blocks.len();
    let mut reachable = vec![false; n];
    let mut q = VecDeque::new();
    if n > 0 {
        reachable[0] = true;
        q.push_back(0usize);
    }
    while let Some(u) = q.pop_front() {
        for v in term_succs(&blocks[u].term) {
            if v < n && !reachable[v] {
                reachable[v] = true;
                q.push_back(v);
            }
        }
    }

    let mut old_to_new = HashMap::new();
    let mut new_blocks = Vec::with_capacity(n);
    for (old_id, bb) in blocks.iter().enumerate() {
        if reachable[old_id] {
            let nid = new_blocks.len();
            old_to_new.insert(old_id, nid);
            new_blocks.push(bb.clone());
        }
    }
    for (nid, bb) in new_blocks.iter_mut().enumerate() {
        bb.id = nid;
        bb.term = match bb.term.clone() {
            TermKind::Return => TermKind::Return,
            TermKind::Branch(t) => TermKind::Branch(old_to_new[&t]),
            TermKind::CondBranch { pred_reg, negated, t_target, f_target } => {
                TermKind::CondBranch {
                    pred_reg,
                    negated,
                    t_target: old_to_new[&t_target],
                    f_target: old_to_new[&f_target],
                }
            }
        };
    }
    *blocks = new_blocks;
}

fn compute_pred_counts(blocks: &[BasicBlock]) -> Vec<usize> {
    let n = blocks.len();
    let mut preds = vec![0usize; n];
    if n > 0 {
        preds[0] = 1; // function entry
    }
    for bb in blocks {
        match &bb.term {
            TermKind::Return => {}
            TermKind::Branch(t) => preds[*t] += 1,
            TermKind::CondBranch { t_target, f_target, .. } => {
                preds[*t_target] += 1;
                preds[*f_target] += 1;
            }
        }
    }
    preds
}

fn is_pure_return(bb: &BasicBlock) -> bool {
    bb.body.is_empty() && matches!(bb.term, TermKind::Return)
}

fn structure_cfg(blocks: &mut Vec<BasicBlock>) {
    let n = blocks.len();
    if n == 0 {
        return;
    }
    let mut alive = vec![true; n];
    let mut preds = compute_pred_counts(blocks);

    loop {
        let mut changed = false;

        for i in 0..n {
            if !alive[i] {
                continue;
            }
            loop {
                let mut inner_changed = false;

                // Normalize CondBranch where both targets are identical
                if let TermKind::CondBranch { t_target, f_target, .. } = blocks[i].term {
                    if t_target == f_target {
                        blocks[i].term = TermKind::Branch(t_target);
                        if preds[t_target] > 0 {
                            preds[t_target] -= 1;
                        }
                        inner_changed = true;
                    }
                }

                // Rule 1: Inline empty pure-return targets
                if !inner_changed {
                    if let TermKind::CondBranch { ref pred_reg, negated, t_target, f_target } = blocks[i].term.clone() {
                        if t_target != i && alive[t_target] && is_pure_return(&blocks[t_target]) {
                            blocks[i].body.push(Node::If {
                                pred_reg: pred_reg.clone(),
                                negated,
                                then_body: vec![Node::Return],
                            });
                            blocks[i].term = TermKind::Branch(f_target);
                            if preds[t_target] > 0 {
                                preds[t_target] -= 1;
                            }
                            if preds[t_target] == 0 {
                                alive[t_target] = false;
                            }
                            inner_changed = true;
                        } else if f_target != i && alive[f_target] && is_pure_return(&blocks[f_target]) {
                            blocks[i].body.push(Node::If {
                                pred_reg: pred_reg.clone(),
                                negated: !negated,
                                then_body: vec![Node::Return],
                            });
                            blocks[i].term = TermKind::Branch(t_target);
                            if preds[f_target] > 0 {
                                preds[f_target] -= 1;
                            }
                            if preds[f_target] == 0 {
                                alive[f_target] = false;
                            }
                            inner_changed = true;
                        }
                    }
                }

                // Rule 2: Single-predecessor linear fusion
                if !inner_changed {
                    if let TermKind::Branch(t) = blocks[i].term {
                        if t != 0 && t != i && alive[t] && preds[t] == 1 {
                            let mut tbody = std::mem::take(&mut blocks[t].body);
                            let tterm = blocks[t].term.clone();
                            blocks[i].body.append(&mut tbody);
                            blocks[i].term = tterm;
                            blocks[t].term = TermKind::Return;
                            alive[t] = false;
                            preds[t] = 0;
                            inner_changed = true;
                        }
                    }
                }

                // Rule 3: Simple self-loop (`do { body } while (cond);`)
                if !inner_changed {
                    if let TermKind::CondBranch { ref pred_reg, negated, t_target, f_target } = blocks[i].term.clone() {
                        if t_target == i && f_target != i {
                            let loop_body = std::mem::take(&mut blocks[i].body);
                            blocks[i].body.push(Node::DoWhile {
                                body: loop_body,
                                pred_reg: pred_reg.clone(),
                                negated,
                            });
                            blocks[i].term = TermKind::Branch(f_target);
                            if preds[i] > 0 {
                                preds[i] -= 1;
                            }
                            inner_changed = true;
                        } else if f_target == i && t_target != i {
                            let loop_body = std::mem::take(&mut blocks[i].body);
                            blocks[i].body.push(Node::DoWhile {
                                body: loop_body,
                                pred_reg: pred_reg.clone(),
                                negated: !negated,
                            });
                            blocks[i].term = TermKind::Branch(t_target);
                            if preds[i] > 0 {
                                preds[i] -= 1;
                            }
                            inner_changed = true;
                        }
                    }
                }

                // Rule 4: `If`-skip collapse and `If-Else` diamond collapse
                if !inner_changed {
                    if let TermKind::CondBranch { ref pred_reg, negated, t_target, f_target } = blocks[i].term.clone() {
                        // 4a: If (cond) { T } then fall into F
                        if t_target != 0 && t_target != i && alive[t_target] && preds[t_target] == 1 {
                            match blocks[t_target].term {
                                TermKind::Branch(j) if j == f_target => {
                                    let tbody = std::mem::take(&mut blocks[t_target].body);
                                    blocks[i].body.push(Node::If {
                                        pred_reg: pred_reg.clone(),
                                        negated,
                                        then_body: tbody,
                                    });
                                    blocks[i].term = TermKind::Branch(f_target);
                                    blocks[t_target].term = TermKind::Return;
                                    alive[t_target] = false;
                                    preds[t_target] = 0;
                                    if preds[f_target] > 0 {
                                        preds[f_target] -= 1;
                                    }
                                    inner_changed = true;
                                }
                                TermKind::Return => {
                                    let mut tbody = std::mem::take(&mut blocks[t_target].body);
                                    tbody.push(Node::Return);
                                    blocks[i].body.push(Node::If {
                                        pred_reg: pred_reg.clone(),
                                        negated,
                                        then_body: tbody,
                                    });
                                    blocks[i].term = TermKind::Branch(f_target);
                                    alive[t_target] = false;
                                    preds[t_target] = 0;
                                    inner_changed = true;
                                }
                                _ => {}
                            }
                        }
                        // 4b: If (!cond) { F } then fall into T
                        if !inner_changed && f_target != 0 && f_target != i && alive[f_target] && preds[f_target] == 1 {
                            match blocks[f_target].term {
                                TermKind::Branch(j) if j == t_target => {
                                    let fbody = std::mem::take(&mut blocks[f_target].body);
                                    blocks[i].body.push(Node::If {
                                        pred_reg: pred_reg.clone(),
                                        negated: !negated,
                                        then_body: fbody,
                                    });
                                    blocks[i].term = TermKind::Branch(t_target);
                                    blocks[f_target].term = TermKind::Return;
                                    alive[f_target] = false;
                                    preds[f_target] = 0;
                                    if preds[t_target] > 0 {
                                        preds[t_target] -= 1;
                                    }
                                    inner_changed = true;
                                }
                                TermKind::Return => {
                                    let mut fbody = std::mem::take(&mut blocks[f_target].body);
                                    fbody.push(Node::Return);
                                    blocks[i].body.push(Node::If {
                                        pred_reg: pred_reg.clone(),
                                        negated: !negated,
                                        then_body: fbody,
                                    });
                                    blocks[i].term = TermKind::Branch(t_target);
                                    alive[f_target] = false;
                                    preds[f_target] = 0;
                                    inner_changed = true;
                                }
                                _ => {}
                            }
                        }
                        // 4c: If-else diamond to join J (or both Return)
                        if !inner_changed
                            && t_target != 0 && f_target != 0 && t_target != i && f_target != i
                            && t_target != f_target && alive[t_target] && alive[f_target]
                            && preds[t_target] == 1 && preds[f_target] == 1
                        {
                            match (blocks[t_target].term.clone(), blocks[f_target].term.clone()) {
                                (TermKind::Branch(j1), TermKind::Branch(j2)) if j1 == j2 && j1 != t_target && j1 != f_target => {
                                    let tbody = std::mem::take(&mut blocks[t_target].body);
                                    let fbody = std::mem::take(&mut blocks[f_target].body);
                                    blocks[i].body.push(Node::IfElse {
                                        pred_reg: pred_reg.clone(),
                                        negated,
                                        then_body: tbody,
                                        else_body: fbody,
                                    });
                                    blocks[i].term = TermKind::Branch(j1);
                                    blocks[t_target].term = TermKind::Return;
                                    blocks[f_target].term = TermKind::Return;
                                    alive[t_target] = false;
                                    alive[f_target] = false;
                                    preds[t_target] = 0;
                                    preds[f_target] = 0;
                                    if preds[j1] > 0 {
                                        preds[j1] -= 1;
                                    }
                                    inner_changed = true;
                                }
                                (TermKind::Return, TermKind::Return) => {
                                    let mut tbody = std::mem::take(&mut blocks[t_target].body);
                                    let mut fbody = std::mem::take(&mut blocks[f_target].body);
                                    tbody.push(Node::Return);
                                    fbody.push(Node::Return);
                                    blocks[i].body.push(Node::IfElse {
                                        pred_reg: pred_reg.clone(),
                                        negated,
                                        then_body: tbody,
                                        else_body: fbody,
                                    });
                                    blocks[i].term = TermKind::Return;
                                    alive[t_target] = false;
                                    alive[f_target] = false;
                                    preds[t_target] = 0;
                                    preds[f_target] = 0;
                                    inner_changed = true;
                                }
                                _ => {}
                            }
                        }
                    }
                }

                if inner_changed {
                    changed = true;
                } else {
                    break;
                }
            }
        }

        if !changed {
            break;
        }
    }
    remap_block_ids(blocks);
}

struct TarjanState<'a> {
    blocks: &'a [BasicBlock],
    region: &'a HashSet<usize>,
    loop_header: Option<usize>,
    index_counter: usize,
    indices: HashMap<usize, usize>,
    lowlink: HashMap<usize, usize>,
    on_stack: HashSet<usize>,
    stack: Vec<usize>,
    sccs_rev_topo: Vec<Vec<usize>>,
}

impl<'a> TarjanState<'a> {
    fn visit(&mut self, start: usize) {
        enum FrameAction {
            Enter(usize),
            NextSucc { u: usize, succs: Vec<usize>, pos: usize },
        }
        let mut call_stack = vec![FrameAction::Enter(start)];
        while let Some(frame) = call_stack.pop() {
            match frame {
                FrameAction::Enter(u) => {
                    if self.indices.contains_key(&u) {
                        continue;
                    }
                    let idx = self.index_counter;
                    self.index_counter += 1;
                    self.indices.insert(u, idx);
                    self.lowlink.insert(u, idx);
                    self.on_stack.insert(u);
                    self.stack.push(u);

                    let succs: Vec<usize> = term_succs(&self.blocks[u].term)
                        .into_iter()
                        .filter(|v| self.region.contains(v) && Some(*v) != self.loop_header)
                        .collect();
                    call_stack.push(FrameAction::NextSucc { u, succs, pos: 0 });
                }
                FrameAction::NextSucc { u, succs, pos } => {
                    if pos < succs.len() {
                        let v = succs[pos];
                        if !self.indices.contains_key(&v) {
                            call_stack.push(FrameAction::NextSucc { u, succs, pos: pos + 1 });
                            call_stack.push(FrameAction::Enter(v));
                        } else {
                            if self.on_stack.contains(&v) {
                                let v_idx = self.indices[&v];
                                let u_low = self.lowlink[&u];
                                if v_idx < u_low {
                                    self.lowlink.insert(u, v_idx);
                                }
                            }
                            call_stack.push(FrameAction::NextSucc { u, succs, pos: pos + 1 });
                        }
                    } else {
                        // Finished all successors of u; propagate lowlink to caller if any
                        if let Some(FrameAction::NextSucc { u: parent, pos: next_pos, .. }) = call_stack.last() {
                            if *next_pos > 0 {
                                let p_low = self.lowlink[parent];
                                let u_low = self.lowlink[&u];
                                if u_low < p_low {
                                    self.lowlink.insert(*parent, u_low);
                                }
                            }
                        }
                        if self.lowlink[&u] == self.indices[&u] {
                            let mut comp = Vec::new();
                            while let Some(w) = self.stack.pop() {
                                self.on_stack.remove(&w);
                                comp.push(w);
                                if w == u {
                                    break;
                                }
                            }
                            self.sccs_rev_topo.push(comp);
                        }
                    }
                }
            }
        }
    }
}

fn tarjan_topo_sccs(
    blocks: &[BasicBlock],
    region: &HashSet<usize>,
    entry: usize,
    loop_header: Option<usize>,
) -> Vec<Vec<usize>> {
    let mut ts = TarjanState {
        blocks,
        region,
        loop_header,
        index_counter: 0,
        indices: HashMap::new(),
        lowlink: HashMap::new(),
        on_stack: HashSet::new(),
        stack: Vec::new(),
        sccs_rev_topo: Vec::new(),
    };
    ts.visit(entry);
    ts.sccs_rev_topo.reverse();
    ts.sccs_rev_topo
}

fn emit_jump_nodes(
    blocks: &[BasicBlock],
    target: usize,
    region: &HashSet<usize>,
    loop_header: Option<usize>,
    out: &mut Vec<Node>,
) {
    if Some(target) == loop_header {
        out.push(Node::Continue);
    } else if !region.contains(&target) {
        if is_pure_return(&blocks[target]) {
            out.push(Node::Return);
        } else {
            out.push(Node::SetBb(target));
            out.push(Node::Break);
        }
    } else {
        out.push(Node::SetBb(target));
    }
}

fn emit_block_term_nodes(
    blocks: &[BasicBlock],
    term: &TermKind,
    region: &HashSet<usize>,
    loop_header: Option<usize>,
    out: &mut Vec<Node>,
) {
    match term {
        TermKind::Return => out.push(Node::Return),
        TermKind::Branch(t) => emit_jump_nodes(blocks, *t, region, loop_header, out),
        TermKind::CondBranch { pred_reg, negated, t_target, f_target } => {
            let mut tbody = Vec::new();
            let mut fbody = Vec::new();
            emit_jump_nodes(blocks, *t_target, region, loop_header, &mut tbody);
            emit_jump_nodes(blocks, *f_target, region, loop_header, &mut fbody);
            out.push(Node::IfElse {
                pred_reg: pred_reg.clone(),
                negated: *negated,
                then_body: tbody,
                else_body: fbody,
            });
        }
    }
}

struct InlineCtx<'a> {
    blocks: &'a [BasicBlock],
    region: &'a HashSet<usize>,
    loop_header: Option<usize>,
    sccs: &'a [Vec<usize>],
    scc_of: &'a HashMap<usize, usize>,
    scc_is_cycle: &'a [bool],
    scc_in_count: &'a [usize],
    emitted: Vec<bool>,
    next_scope_id: &'a mut usize,
    needs_bb: &'a mut bool,
}

impl<'a> InlineCtx<'a> {
    fn is_inlinable_target(&self, target: usize, allow_cycle: bool, depth: usize, max_depth: usize) -> bool {
        if Some(target) == self.loop_header || !self.region.contains(&target) {
            return false;
        }
        if is_pure_return(&self.blocks[target]) {
            return false;
        }
        let Some(&sj) = self.scc_of.get(&target) else {
            return false;
        };
        if self.emitted[sj] || self.scc_in_count[sj] != 1 || depth >= max_depth {
            return false;
        }
        if self.scc_is_cycle[sj] {
            if !allow_cycle {
                return false;
            }
            // Only inline 1-entry reducible loops
            let comp = &self.sccs[sj];
            let comp_set: HashSet<usize> = comp.iter().copied().collect();
            let entries = self.find_scc_entries(&comp_set, target, sj == 0);
            return entries.len() == 1 && entries[0] == target;
        }
        true
    }

    fn target_exits_always(&self, target: usize) -> bool {
        Some(target) == self.loop_header
            || !self.region.contains(&target)
            || is_pure_return(&self.blocks[target])
    }

    fn find_scc_entries(&self, comp_set: &HashSet<usize>, region_entry: usize, is_root: bool) -> Vec<usize> {
        let mut entry_set = BTreeSet::new();
        if is_root && comp_set.contains(&region_entry) {
            entry_set.insert(region_entry);
        }
        for &p in self.region {
            if comp_set.contains(&p) {
                continue;
            }
            for v in term_succs(&self.blocks[p].term) {
                if comp_set.contains(&v) && Some(v) != self.loop_header {
                    entry_set.insert(v);
                }
            }
        }
        entry_set.into_iter().collect()
    }

    fn emit_jump(&self, target: usize, out: &mut Vec<Node>) {
        emit_jump_nodes(self.blocks, target, self.region, self.loop_header, out);
    }

    fn emit_scc_body(&mut self, si: usize, entry_hint: usize, depth: usize, out: &mut Vec<Node>) {
        self.emitted[si] = true;
        if !self.scc_is_cycle[si] {
            let mut cur = self.sccs[si][0];
            loop {
                let bb = &self.blocks[cur];
                out.extend(bb.body.iter().cloned());
                match &bb.term {
                    TermKind::Return => {
                        out.push(Node::Return);
                        break;
                    }
                    TermKind::Branch(t) => {
                        if self.is_inlinable_target(*t, true, depth, 14) {
                            let sj = self.scc_of[t];
                            if !self.scc_is_cycle[sj] {
                                self.emitted[sj] = true;
                                cur = self.sccs[sj][0];
                                continue;
                            } else {
                                self.emit_scc_body(sj, *t, depth, out);
                                break;
                            }
                        } else {
                            self.emit_jump(*t, out);
                            break;
                        }
                    }
                    TermKind::CondBranch { pred_reg, negated, t_target, f_target } => {
                        if self.target_exits_always(*t_target) && self.is_inlinable_target(*f_target, true, depth, 14) {
                            let mut tbody = Vec::new();
                            self.emit_jump(*t_target, &mut tbody);
                            out.push(Node::If {
                                pred_reg: pred_reg.clone(),
                                negated: *negated,
                                then_body: tbody,
                            });
                            let sj = self.scc_of[f_target];
                            if !self.scc_is_cycle[sj] {
                                self.emitted[sj] = true;
                                cur = self.sccs[sj][0];
                                continue;
                            } else {
                                self.emit_scc_body(sj, *f_target, depth, out);
                                break;
                            }
                        } else if self.target_exits_always(*f_target) && self.is_inlinable_target(*t_target, true, depth, 14) {
                            let mut fbody = Vec::new();
                            self.emit_jump(*f_target, &mut fbody);
                            out.push(Node::If {
                                pred_reg: pred_reg.clone(),
                                negated: !negated,
                                then_body: fbody,
                            });
                            let sj = self.scc_of[t_target];
                            if !self.scc_is_cycle[sj] {
                                self.emitted[sj] = true;
                                cur = self.sccs[sj][0];
                                continue;
                            } else {
                                self.emit_scc_body(sj, *t_target, depth, out);
                                break;
                            }
                        } else {
                            let mut tbody = Vec::new();
                            let mut fbody = Vec::new();
                            if self.is_inlinable_target(*t_target, true, depth + 1, 14) {
                                let sj = self.scc_of[t_target];
                                self.emit_scc_body(sj, *t_target, depth + 1, &mut tbody);
                            } else {
                                self.emit_jump(*t_target, &mut tbody);
                            }
                            if self.is_inlinable_target(*f_target, true, depth + 1, 14) {
                                let sj = self.scc_of[f_target];
                                self.emit_scc_body(sj, *f_target, depth + 1, &mut fbody);
                            } else {
                                self.emit_jump(*f_target, &mut fbody);
                            }
                            out.push(Node::IfElse {
                                pred_reg: pred_reg.clone(),
                                negated: *negated,
                                then_body: tbody,
                                else_body: fbody,
                            });
                            break;
                        }
                    }
                }
            }
            return;
        }

        // Cyclic SCC
        let comp = &self.sccs[si];
        let comp_set: HashSet<usize> = comp.iter().copied().collect();
        let entries = self.find_scc_entries(&comp_set, entry_hint, si == 0);

        let mut continue_outer = false;
        let mut break_outer_set = BTreeSet::new();
        for &u in &comp_set {
            for v in term_succs(&self.blocks[u].term) {
                if comp_set.contains(&v) {
                    continue;
                }
                if Some(v) == self.loop_header {
                    continue_outer = true;
                } else if !self.region.contains(&v) && !is_pure_return(&self.blocks[v]) {
                    break_outer_set.insert(v);
                }
            }
        }

        if entries.len() == 1 {
            let h = entries[0];
            let loop_body = structure_region(
                self.blocks,
                &comp_set,
                h,
                Some(h),
                self.next_scope_id,
                self.needs_bb,
            );
            out.push(Node::Loop { body: loop_body });
        } else {
            *self.needs_bb = true;
            let mut sorted_ids = comp.clone();
            sorted_ids.sort_unstable();
            let scc_blocks: Vec<BasicBlock> = sorted_ids.iter().map(|id| self.blocks[*id].clone()).collect();
            let mut exit_set = BTreeSet::new();
            for &u in &comp_set {
                for v in term_succs(&self.blocks[u].term) {
                    if !comp_set.contains(&v) {
                        exit_set.insert(v);
                    }
                }
            }
            if si == 0 {
                out.push(Node::SetBb(entry_hint));
            }
            out.push(Node::SwitchLoop {
                blocks: scc_blocks,
                block_ids: comp_set,
                exit_targets: exit_set.into_iter().collect(),
            });
        }

        if continue_outer {
            if let Some(h_outer) = self.loop_header {
                *self.needs_bb = true;
                let sid = *self.next_scope_id;
                *self.next_scope_id += 1;
                out.push(Node::IfBb {
                    scope_id: sid,
                    targets: vec![h_outer],
                    always_run: false,
                    body: vec![Node::Continue],
                });
            }
        }
        if !break_outer_set.is_empty() {
            *self.needs_bb = true;
            let sid = *self.next_scope_id;
            *self.next_scope_id += 1;
            out.push(Node::IfBb {
                scope_id: sid,
                targets: break_outer_set.into_iter().collect(),
                always_run: false,
                body: vec![Node::Break],
            });
        }
    }
}

fn structure_region(
    blocks: &[BasicBlock],
    region: &HashSet<usize>,
    entry: usize,
    loop_header: Option<usize>,
    next_scope_id: &mut usize,
    needs_bb: &mut bool,
) -> Vec<Node> {
    let sccs = tarjan_topo_sccs(blocks, region, entry, loop_header);
    let m = sccs.len();
    let mut scc_of = HashMap::with_capacity(region.len());
    let mut scc_is_cycle = vec![false; m];
    for (si, comp) in sccs.iter().enumerate() {
        for &u in comp {
            scc_of.insert(u, si);
        }
        scc_is_cycle[si] = comp.len() > 1
            || (term_succs(&blocks[comp[0]].term).contains(&comp[0])
                && Some(comp[0]) != loop_header);
    }

    let mut scc_in_count = vec![0usize; m];
    if m > 0 {
        scc_in_count[0] = 1;
    }
    for (si, comp) in sccs.iter().enumerate() {
        for &u in comp {
            for v in term_succs(&blocks[u].term) {
                if region.contains(&v) && Some(v) != loop_header {
                    let sj = scc_of[&v];
                    if sj != si {
                        scc_in_count[sj] += 1;
                    }
                }
            }
        }
    }

    let mut ctx = InlineCtx {
        blocks,
        region,
        loop_header,
        sccs: &sccs,
        scc_of: &scc_of,
        scc_is_cycle: &scc_is_cycle,
        scc_in_count: &scc_in_count,
        emitted: vec![false; m],
        next_scope_id,
        needs_bb,
    };

    let mut out = Vec::with_capacity(m);
    for idx in 0..m {
        if ctx.emitted[idx] {
            continue;
        }
        let mut body = Vec::new();
        let entries = if ctx.scc_is_cycle[idx] {
            let comp_set: HashSet<usize> = ctx.sccs[idx].iter().copied().collect();
            ctx.find_scc_entries(&comp_set, entry, idx == 0)
        } else {
            vec![ctx.sccs[idx][0]]
        };
        let hint = if idx == 0 { entry } else { entries[0] };
        ctx.emit_scc_body(idx, hint, 0, &mut body);

        if idx == 0 && ctx.emitted.iter().all(|&e| e) && loop_header.is_none() && !nodes_use_bb(&body) {
            return body;
        }
        let sid = *ctx.next_scope_id;
        *ctx.next_scope_id += 1;
        if idx > 0 {
            *ctx.needs_bb = true;
        }
        out.push(Node::IfBb {
            scope_id: sid,
            targets: entries,
            always_run: idx == 0,
            body,
        });
    }

    out
}

fn nodes_use_bb(nodes: &[Node]) -> bool {
    for n in nodes {
        match n {
            Node::SetBb(_) | Node::SwitchLoop { .. } => return true,
            Node::IfBb { always_run, body, .. } => {
                if !always_run || nodes_use_bb(body) {
                    return true;
                }
            }
            Node::If { then_body, .. } => {
                if nodes_use_bb(then_body) {
                    return true;
                }
            }
            Node::IfElse { then_body, else_body, .. } => {
                if nodes_use_bb(then_body) || nodes_use_bb(else_body) {
                    return true;
                }
            }
            Node::DoWhile { body, .. } | Node::Loop { body } => {
                if nodes_use_bb(body) {
                    return true;
                }
            }
            Node::Stmt(_) | Node::Return | Node::Break | Node::Continue => {}
        }
    }
    false
}

pub fn collect_used_regs_in_nodes(nodes: &[Node], used: &mut HashSet<String>) {
    for n in nodes {
        match n {
            Node::Stmt(s) => match s {
                Stmt::Instr { guard, operands, .. } => {
                    if let Some(g) = guard {
                        used.insert(g.pred_reg.clone());
                    }
                    for op in operands {
                        collect_regs_op(op, used);
                    }
                }
                Stmt::Call { guard, .. } => {
                    if let Some(g) = guard {
                        used.insert(g.pred_reg.clone());
                    }
                }
                Stmt::Label(_) => {}
            },
            Node::Return | Node::Break | Node::Continue | Node::SetBb(_) => {}
            Node::If { pred_reg, then_body, .. } => {
                used.insert(pred_reg.clone());
                collect_used_regs_in_nodes(then_body, used);
            }
            Node::IfElse { pred_reg, then_body, else_body, .. } => {
                used.insert(pred_reg.clone());
                collect_used_regs_in_nodes(then_body, used);
                collect_used_regs_in_nodes(else_body, used);
            }
            Node::DoWhile { body, pred_reg, .. } => {
                used.insert(pred_reg.clone());
                collect_used_regs_in_nodes(body, used);
            }
            Node::IfBb { body, .. } | Node::Loop { body } => {
                collect_used_regs_in_nodes(body, used);
            }
            Node::SwitchLoop { blocks, .. } => {
                for bb in blocks {
                    collect_used_regs_in_nodes(&bb.body, used);
                    if let TermKind::CondBranch { pred_reg, .. } = &bb.term {
                        used.insert(pred_reg.clone());
                    }
                }
            }
        }
    }
}

pub fn collect_regs_op(op: &Operand, used: &mut HashSet<String>) {
    match op {
        Operand::Reg(r) => { used.insert(r.clone()); }
        Operand::Pair(a, b) => { collect_regs_op(a, used); collect_regs_op(b, used); }
        Operand::Vec(v) => { for x in v { collect_regs_op(x, used); } }
        Operand::Addr { base, .. } => collect_regs_op(base, used),
        Operand::TexAddr { obj, coords } => {
            collect_regs_op(obj, used);
            for c in coords { collect_regs_op(c, used); }
        }
        Operand::Neg(inner) => collect_regs_op(inner, used),
        _ => {}
    }
}

pub fn build_cfg(stmts: &[Stmt]) -> Result<FunctionCfg, String> {
    if stmts.is_empty() {
        return Ok(FunctionCfg {
            nodes: Vec::new(),
            needs_bb: false,
        });
    }

    let has_branch = stmts.iter().any(|s| matches!(s, Stmt::Instr { opcode, .. } if opcode == "bra"));
    if !has_branch {
        let filtered: Vec<Node> = stmts
            .iter()
            .filter(|s| !matches!(s, Stmt::Label(_)))
            .cloned()
            .map(Node::Stmt)
            .collect();
        return Ok(FunctionCfg {
            nodes: filtered,
            needs_bb: false,
        });
    }

    enum RawTerm {
        Fallthrough,
        Return,
        Uncond(String),
        Cond(Guard, String),
    }

    let mut blocks: Vec<BasicBlock> = Vec::new();
    let mut label_to_bb: HashMap<String, usize> = HashMap::new();
    let mut pending_nodes: Vec<Node> = Vec::new();
    let mut raw_terms: Vec<RawTerm> = Vec::new();

    for stmt in stmts {
        match stmt {
            Stmt::Label(lbl) => {
                if !pending_nodes.is_empty() {
                    let id = blocks.len();
                    blocks.push(BasicBlock {
                        id,
                        body: std::mem::take(&mut pending_nodes),
                        term: TermKind::Return,
                    });
                    raw_terms.push(RawTerm::Fallthrough);
                }
                label_to_bb.insert(lbl.clone(), blocks.len());
            }
            other => {
                if let Some(opt_lbl) = is_uncond_branch_or_exit(other) {
                    let id = blocks.len();
                    blocks.push(BasicBlock {
                        id,
                        body: std::mem::take(&mut pending_nodes),
                        term: TermKind::Return,
                    });
                    raw_terms.push(match opt_lbl {
                        Some(l) => RawTerm::Uncond(l),
                        None => RawTerm::Return,
                    });
                } else if let Some((g, lbl)) = is_cond_branch(other) {
                    let id = blocks.len();
                    blocks.push(BasicBlock {
                        id,
                        body: std::mem::take(&mut pending_nodes),
                        term: TermKind::Return,
                    });
                    raw_terms.push(RawTerm::Cond(g, lbl));
                } else {
                    pending_nodes.push(Node::Stmt(other.clone()));
                }
            }
        }
    }

    if !pending_nodes.is_empty() || blocks.is_empty() {
        let id = blocks.len();
        blocks.push(BasicBlock {
            id,
            body: pending_nodes,
            term: TermKind::Return,
        });
        raw_terms.push(RawTerm::Return);
    }

    let num_blocks = blocks.len();
    let mut extra_ret_id: Option<usize> = None;
    for i in 0..num_blocks {
        blocks[i].term = match &raw_terms[i] {
            RawTerm::Return => TermKind::Return,
            RawTerm::Fallthrough => {
                if i + 1 < num_blocks { TermKind::Branch(i + 1) } else { TermKind::Return }
            }
            RawTerm::Uncond(lbl) => {
                let target = *label_to_bb
                    .get(lbl)
                    .ok_or_else(|| format!("unresolved branch target label '{lbl}'"))?;
                TermKind::Branch(target)
            }
            RawTerm::Cond(g, lbl) => {
                let t_target = *label_to_bb
                    .get(lbl)
                    .ok_or_else(|| format!("unresolved guarded branch target '{lbl}'"))?;
                let f_target = if i + 1 < num_blocks {
                    i + 1
                } else {
                    *extra_ret_id.get_or_insert_with(|| blocks.len())
                };
                TermKind::CondBranch {
                    pred_reg: g.pred_reg.clone(),
                    negated: g.negated,
                    t_target,
                    f_target,
                }
            }
        };
    }
    if let Some(rid) = extra_ret_id {
        blocks.push(BasicBlock {
            id: rid,
            body: Vec::new(),
            term: TermKind::Return,
        });
    }

    remap_block_ids(&mut blocks);
    structure_cfg(&mut blocks);

    let all_region: HashSet<usize> = (0..blocks.len()).collect();
    let mut next_scope_id = 0usize;
    let mut needs_bb = false;
    let nodes = structure_region(&blocks, &all_region, 0, None, &mut next_scope_id, &mut needs_bb);
    let needs_bb = needs_bb || nodes_use_bb(&nodes);
    Ok(FunctionCfg { nodes, needs_bb })
}
