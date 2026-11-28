use std::collections::HashMap;

use crate::ast::*;

#[derive(Debug, Clone, PartialEq, Eq)]
enum TokKind {
    Ident(String),
    Int(i128),
    F32Bits(u32),
    F64Bits(u64),
    FloatLit(String),
    Str(String),
    LParen,
    RParen,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    LAngle,
    RAngle,
    Comma,
    Semi,
    Colon,
    Equal,
    Plus,
    Minus,
    At,
    Bang,
    Pipe,
}

#[derive(Debug, Clone)]
struct Tok {
    kind: TokKind,
    line: usize,
}

fn is_ident_start(b: u8) -> bool {
    b.is_ascii_alphabetic() || matches!(b, b'_' | b'$' | b'%' | b'.')
}

fn is_ident_cont(b: u8) -> bool {
    b.is_ascii_alphanumeric() || matches!(b, b'_' | b'$' | b'.')
}

fn tokenize(src: &str) -> Result<Vec<Tok>, String> {
    let bytes = src.as_bytes();
    let n = bytes.len();
    let mut i = 0usize;
    let mut line = 1usize;
    let mut toks = Vec::with_capacity(n / 6 + 64);

    while i < n {
        let b = bytes[i];
        if b == b'\n' {
            line += 1;
            i += 1;
            continue;
        }
        if b.is_ascii_whitespace() {
            i += 1;
            continue;
        }
        if b == b'/' && i + 1 < n && bytes[i + 1] == b'/' {
            i += 2;
            while i < n && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if b == b'/' && i + 1 < n && bytes[i + 1] == b'*' {
            i += 2;
            while i + 1 < n && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                if bytes[i] == b'\n' {
                    line += 1;
                }
                i += 1;
            }
            if i + 1 < n {
                i += 2;
            } else {
                i = n;
            }
            continue;
        }

        match b {
            b'(' => { toks.push(Tok { kind: TokKind::LParen, line }); i += 1; }
            b')' => { toks.push(Tok { kind: TokKind::RParen, line }); i += 1; }
            b'{' => { toks.push(Tok { kind: TokKind::LBrace, line }); i += 1; }
            b'}' => { toks.push(Tok { kind: TokKind::RBrace, line }); i += 1; }
            b'[' => { toks.push(Tok { kind: TokKind::LBracket, line }); i += 1; }
            b']' => { toks.push(Tok { kind: TokKind::RBracket, line }); i += 1; }
            b'<' => { toks.push(Tok { kind: TokKind::LAngle, line }); i += 1; }
            b'>' => { toks.push(Tok { kind: TokKind::RAngle, line }); i += 1; }
            b',' => { toks.push(Tok { kind: TokKind::Comma, line }); i += 1; }
            b';' => { toks.push(Tok { kind: TokKind::Semi, line }); i += 1; }
            b':' => { toks.push(Tok { kind: TokKind::Colon, line }); i += 1; }
            b'=' => { toks.push(Tok { kind: TokKind::Equal, line }); i += 1; }
            b'+' => { toks.push(Tok { kind: TokKind::Plus, line }); i += 1; }
            b'-' => { toks.push(Tok { kind: TokKind::Minus, line }); i += 1; }
            b'@' => { toks.push(Tok { kind: TokKind::At, line }); i += 1; }
            b'!' => { toks.push(Tok { kind: TokKind::Bang, line }); i += 1; }
            b'|' => { toks.push(Tok { kind: TokKind::Pipe, line }); i += 1; }
            b'"' => {
                i += 1;
                let start = i;
                while i < n && bytes[i] != b'"' {
                    if bytes[i] == b'\\' && i + 1 < n {
                        i += 2;
                    } else {
                        if bytes[i] == b'\n' {
                            line += 1;
                        }
                        i += 1;
                    }
                }
                let s = src[start..i].to_string();
                if i < n {
                    i += 1;
                }
                toks.push(Tok { kind: TokKind::Str(s), line });
            }
            b'0'..=b'9' => {
                let start = i;
                // Check 0fXXXXXXXX or 0dXXXXXXXXXXXXXXXX
                if b == b'0' && i + 1 < n && (bytes[i + 1] == b'f' || bytes[i + 1] == b'F') {
                    i += 2;
                    let hstart = i;
                    while i < n && bytes[i].is_ascii_hexdigit() {
                        i += 1;
                    }
                    let bits = u32::from_str_radix(&src[hstart..i], 16)
                        .map_err(|e| format!("line {line}: invalid 0f literal: {e}"))?;
                    toks.push(Tok { kind: TokKind::F32Bits(bits), line });
                    continue;
                }
                if b == b'0' && i + 1 < n && (bytes[i + 1] == b'd' || bytes[i + 1] == b'D') {
                    i += 2;
                    let hstart = i;
                    while i < n && bytes[i].is_ascii_hexdigit() {
                        i += 1;
                    }
                    let bits = u64::from_str_radix(&src[hstart..i], 16)
                        .map_err(|e| format!("line {line}: invalid 0d literal: {e}"))?;
                    toks.push(Tok { kind: TokKind::F64Bits(bits), line });
                    continue;
                }
                if b == b'0' && i + 1 < n && (bytes[i + 1] == b'x' || bytes[i + 1] == b'X') {
                    i += 2;
                    let hstart = i;
                    while i < n && bytes[i].is_ascii_hexdigit() {
                        i += 1;
                    }
                    let val = u128::from_str_radix(&src[hstart..i], 16)
                        .map_err(|e| format!("line {line}: invalid hex literal: {e}"))?;
                    if i < n && (bytes[i] == b'U' || bytes[i] == b'u') {
                        i += 1;
                    }
                    toks.push(Tok { kind: TokKind::Int(val as i128), line });
                    continue;
                }
                if b == b'0' && i + 1 < n && (bytes[i + 1] == b'b' || bytes[i + 1] == b'B') {
                    i += 2;
                    let bstart = i;
                    while i < n && (bytes[i] == b'0' || bytes[i] == b'1') {
                        i += 1;
                    }
                    let val = u128::from_str_radix(&src[bstart..i], 2)
                        .map_err(|e| format!("line {line}: invalid bin literal: {e}"))?;
                    if i < n && (bytes[i] == b'U' || bytes[i] == b'u') {
                        i += 1;
                    }
                    toks.push(Tok { kind: TokKind::Int(val as i128), line });
                    continue;
                }
                let mut is_float = false;
                while i < n && bytes[i].is_ascii_digit() {
                    i += 1;
                }
                if i < n && bytes[i] == b'.' && i + 1 < n && bytes[i + 1].is_ascii_digit() {
                    is_float = true;
                    i += 1;
                    while i < n && bytes[i].is_ascii_digit() {
                        i += 1;
                    }
                }
                if i < n && (bytes[i] == b'e' || bytes[i] == b'E') {
                    is_float = true;
                    i += 1;
                    if i < n && (bytes[i] == b'+' || bytes[i] == b'-') {
                        i += 1;
                    }
                    while i < n && bytes[i].is_ascii_digit() {
                        i += 1;
                    }
                }
                if is_float {
                    let s = src[start..i].to_string();
                    if i < n && (bytes[i] == b'f' || bytes[i] == b'F') {
                        i += 1;
                    }
                    toks.push(Tok { kind: TokKind::FloatLit(s), line });
                } else {
                    let raw = &src[start..i];
                    if i < n && (bytes[i] == b'U' || bytes[i] == b'u') {
                        i += 1;
                    }
                    let val = if raw.len() > 1 && raw.starts_with('0') && raw.bytes().all(|c| (b'0'..=b'7').contains(&c)) {
                        u128::from_str_radix(&raw[1..], 8)
                            .map_err(|e| format!("line {line}: invalid octal literal '{raw}': {e}"))?
                    } else {
                        raw.parse::<u128>()
                            .map_err(|e| format!("line {line}: invalid int literal '{raw}': {e}"))?
                    };
                    toks.push(Tok { kind: TokKind::Int(val as i128), line });
                }
            }
            _ if is_ident_start(b) => {
                let start = i;
                i += 1;
                while i < n && is_ident_cont(bytes[i]) {
                    i += 1;
                }
                toks.push(Tok { kind: TokKind::Ident(src[start..i].to_string()), line });
            }
            other => {
                return Err(format!("line {line}: unexpected byte 0x{other:02x} ('{}')", other as char));
            }
        }
    }
    Ok(toks)
}

struct Parser {
    toks: Vec<Tok>,
    pos: usize,
}

impl Parser {
    fn peek(&self) -> Option<&Tok> {
        self.toks.get(self.pos)
    }

    fn peek_ident(&self) -> Option<&str> {
        match self.peek().map(|t| &t.kind) {
            Some(TokKind::Ident(s)) => Some(s.as_str()),
            _ => None,
        }
    }

    fn line(&self) -> usize {
        self.peek().map(|t| t.line).unwrap_or(0)
    }

    fn next(&mut self) -> Option<Tok> {
        if self.pos < self.toks.len() {
            let t = self.toks[self.pos].clone();
            self.pos += 1;
            Some(t)
        } else {
            None
        }
    }

    fn expect_ident(&mut self) -> Result<String, String> {
        let line = self.line();
        match self.next() {
            Some(Tok { kind: TokKind::Ident(s), .. }) => Ok(s),
            other => Err(format!("line {line}: expected identifier, got {:?}", other.map(|t| t.kind))),
        }
    }

    fn eat_kind(&mut self, kind: &TokKind) -> bool {
        if self.peek().map(|t| &t.kind) == Some(kind) {
            self.pos += 1;
            true
        } else {
            false
        }
    }

    fn expect_kind(&mut self, kind: TokKind) -> Result<(), String> {
        let line = self.line();
        if self.eat_kind(&kind) {
            Ok(())
        } else {
            Err(format!("line {line}: expected {:?}, got {:?}", kind, self.peek().map(|t| &t.kind)))
        }
    }

    fn expect_int(&mut self) -> Result<i128, String> {
        let line = self.line();
        let neg = self.eat_kind(&TokKind::Minus);
        match self.next() {
            Some(Tok { kind: TokKind::Int(v), .. }) => Ok(if neg { -v } else { v }),
            other => Err(format!("line {line}: expected integer, got {:?}", other.map(|t| t.kind))),
        }
    }

    fn skip_until_semi(&mut self) {
        while let Some(t) = self.next() {
            if t.kind == TokKind::Semi {
                break;
            }
        }
    }

    fn parse_var_decl(
        &mut self,
        space: StateSpace,
        is_extern: bool,
        msl_prefix: &str,
        allow_semi: bool,
    ) -> Result<VarDecl, String> {
        let mut align = 0u32;
        let mut ptx_type = None;
        while let Some(id) = self.peek_ident().map(|s| s.to_string()) {
            if id == ".align" {
                self.next();
                align = self.expect_int()? as u32;
            } else if let Some(ty) = PtxType::from_str(&id) {
                self.next();
                ptx_type = Some(ty);
                break;
            } else if id.starts_with('.') {
                // Skip qualifiers like .ptr, .global, .volatile, etc.
                self.next();
            } else {
                break;
            }
        }
        let ptx_type = ptx_type.ok_or_else(|| format!("line {}: missing type in var decl", self.line()))?;
        let name = self.expect_ident()?;
        let mut array_len = None;
        if self.eat_kind(&TokKind::LBracket) {
            if self.eat_kind(&TokKind::RBracket) {
                array_len = Some(0);
            } else {
                let n = self.expect_int()? as u32;
                self.expect_kind(TokKind::RBracket)?;
                array_len = Some(n);
            }
        }

        let mut init_bytes = Vec::new();
        if self.eat_kind(&TokKind::Equal) {
            let elem_sz = ptx_type.size_bytes() as usize;
            if self.eat_kind(&TokKind::LBrace) {
                while self.peek().map(|t| &t.kind) != Some(&TokKind::RBrace) {
                    self.parse_init_value(elem_sz, ptx_type, &mut init_bytes)?;
                    if !self.eat_kind(&TokKind::Comma) {
                        break;
                    }
                }
                self.expect_kind(TokKind::RBrace)?;
            } else {
                self.parse_init_value(elem_sz, ptx_type, &mut init_bytes)?;
            }
        }
        if allow_semi {
            self.eat_kind(&TokKind::Semi);
        }
        let expected = match array_len {
            None => ptx_type.size_bytes() as usize,
            Some(n) => (ptx_type.size_bytes() as usize) * (n as usize),
        };
        if !init_bytes.is_empty() && init_bytes.len() < expected {
            init_bytes.resize(expected, 0);
        }
        let msl_id = format!("{msl_prefix}{}", sanitize_ident(&name));
        Ok(VarDecl {
            name,
            msl_id,
            space,
            ptx_type,
            align,
            array_len,
            is_extern,
            init_bytes,
        })
    }

    fn parse_init_value(&mut self, elem_sz: usize, ty: PtxType, out: &mut Vec<u8>) -> Result<(), String> {
        let line = self.line();
        if self.eat_kind(&TokKind::Minus) {
            match self.next() {
                Some(Tok { kind: TokKind::Int(v), .. }) => {
                    push_int_le(-v, elem_sz, out);
                    return Ok(());
                }
                Some(Tok { kind: TokKind::FloatLit(s), .. }) => {
                    let f: f64 = s.parse().unwrap_or(0.0);
                    push_float_le(-f, elem_sz, out);
                    return Ok(());
                }
                _ => return Err(format!("line {line}: invalid negated initializer")),
            }
        }
        match self.next() {
            Some(Tok { kind: TokKind::Int(v), .. }) => {
                if ty == PtxType::F32 && elem_sz == 4 {
                    push_int_le(v, 4, out);
                } else {
                    push_int_le(v, elem_sz, out);
                }
                Ok(())
            }
            Some(Tok { kind: TokKind::F32Bits(b), .. }) => {
                out.extend_from_slice(&b.to_le_bytes());
                Ok(())
            }
            Some(Tok { kind: TokKind::F64Bits(b), .. }) => {
                out.extend_from_slice(&b.to_le_bytes());
                Ok(())
            }
            Some(Tok { kind: TokKind::FloatLit(s), .. }) => {
                let f: f64 = s.parse().unwrap_or(0.0);
                push_float_le(f, elem_sz, out);
                Ok(())
            }
            Some(Tok { kind: TokKind::Ident(_), .. }) => {
                // Symbolic reloc / generic(...) placeholder -> zero bytes
                out.resize(out.len() + elem_sz, 0);
                if self.eat_kind(&TokKind::LParen) {
                    let mut depth = 1;
                    while depth > 0 {
                        match self.next() {
                            Some(Tok { kind: TokKind::LParen, .. }) => depth += 1,
                            Some(Tok { kind: TokKind::RParen, .. }) => depth -= 1,
                            None => break,
                            _ => {}
                        }
                    }
                }
                Ok(())
            }
            other => Err(format!("line {line}: unexpected initializer token {:?}", other.map(|t| t.kind))),
        }
    }

    fn parse_param_list(&mut self, prefix: &str) -> Result<Vec<VarDecl>, String> {
        let mut params = Vec::new();
        self.expect_kind(TokKind::LParen)?;
        while self.peek().map(|t| &t.kind) != Some(&TokKind::RParen) {
            let line = self.line();
            let kw = self.expect_ident()?;
            let space = match kw.as_str() {
                ".param" => StateSpace::Param,
                ".reg" => StateSpace::Reg,
                other => return Err(format!("line {line}: expected .param/.reg in param list, got {other}")),
            };
            let v = self.parse_var_decl(space, false, prefix, false)?;
            params.push(v);
            if !self.eat_kind(&TokKind::Comma) {
                break;
            }
        }
        self.expect_kind(TokKind::RParen)?;
        Ok(params)
    }

    fn parse_function(&mut self, is_entry: bool, is_visible: bool, is_extern: bool) -> Result<FunctionDef, String> {
        let mut ret_params = Vec::new();
        if !is_entry && self.peek().map(|t| &t.kind) == Some(&TokKind::LParen) {
            ret_params = self.parse_param_list("_fret_")?;
        }
        let name = self.expect_ident()?;
        let mut params = Vec::new();
        if self.peek().map(|t| &t.kind) == Some(&TokKind::LParen) {
            params = self.parse_param_list("_farg_")?;
        }

        let mut maxntid = None;
        // Performance / linking directives before `{` or `;`
        while let Some(id) = self.peek_ident().map(|s| s.to_string()) {
            if id == ".maxntid" {
                self.next();
                let x = self.expect_int()? as u32;
                let y = if self.eat_kind(&TokKind::Comma) { self.expect_int()? as u32 } else { 1 };
                let z = if self.eat_kind(&TokKind::Comma) { self.expect_int()? as u32 } else { 1 };
                maxntid = Some([x, y, z]);
            } else if id == ".reqntid" {
                self.next();
                let x = self.expect_int()? as u32;
                let y = if self.eat_kind(&TokKind::Comma) { self.expect_int()? as u32 } else { 1 };
                let z = if self.eat_kind(&TokKind::Comma) { self.expect_int()? as u32 } else { 1 };
                maxntid = Some([x, y, z]);
            } else if matches!(id.as_str(), ".minnctapersm" | ".maxnctapersm" | ".maxnreg") {
                self.next();
                let _ = self.expect_int()?;
            } else if id == ".pragma" {
                self.next();
                self.skip_until_semi();
            } else if id == ".noreturn" || id == ".abi_preserve" || id == ".abi_preserve_control" {
                self.next();
                if matches!(self.peek().map(|t| &t.kind), Some(TokKind::Int(_))) {
                    self.next();
                }
            } else {
                break;
            }
        }

        let mut func = FunctionDef {
            is_entry,
            is_visible,
            is_extern,
            has_body: false,
            name,
            ret_params,
            params,
            maxntid,
            regs: Vec::new(),
            reg_map: HashMap::new(),
            local_vars: Vec::new(),
            shared_vars: Vec::new(),
            call_params: Vec::new(),
            stmts: Vec::new(),
        };

        if self.eat_kind(&TokKind::Semi) {
            return Ok(func);
        }
        func.has_body = true;
        self.expect_kind(TokKind::LBrace)?;
        let mut scopes: Vec<ScopeMaps> = vec![ScopeMaps::default()];
        let mut next_scope_id = 1usize;
        self.parse_block_body(&mut func, &mut scopes, &mut next_scope_id)?;
        Ok(func)
    }

    fn parse_block_body(
        &mut self,
        func: &mut FunctionDef,
        scopes: &mut Vec<ScopeMaps>,
        next_scope_id: &mut usize,
    ) -> Result<(), String> {
        loop {
            match self.peek().map(|t| &t.kind) {
                None => return Err(format!("line {}: unexpected EOF inside function {}", self.line(), func.name)),
                Some(TokKind::RBrace) => {
                    self.next();
                    return Ok(());
                }
                Some(TokKind::LBrace) => {
                    self.next();
                    let sid = *next_scope_id;
                    *next_scope_id += 1;
                    scopes.push(ScopeMaps { scope_id: sid, ..Default::default() });
                    self.parse_block_body(func, scopes, next_scope_id)?;
                    scopes.pop();
                }
                Some(TokKind::Semi) => {
                    self.next();
                }
                _ => {
                    self.parse_body_item(func, scopes)?;
                }
            }
        }
    }

    fn parse_body_item(&mut self, func: &mut FunctionDef, scopes: &mut [ScopeMaps]) -> Result<(), String> {
        // Check directives first
        if let Some(id) = self.peek_ident().map(|s| s.to_string()) {
            match id.as_str() {
                ".reg" => {
                    self.next();
                    let ty_tok = self.expect_ident()?;
                    let ptx_type = PtxType::from_str(&ty_tok)
                        .ok_or_else(|| format!("line {}: unknown .reg type {ty_tok}", self.line()))?;
                    loop {
                        let rname = self.expect_ident()?;
                        let count = if self.eat_kind(&TokKind::LAngle) {
                            let c = self.expect_int()? as u32;
                            self.expect_kind(TokKind::RAngle)?;
                            Some(c)
                        } else {
                            None
                        };
                        let cur = scopes.last_mut().unwrap();
                        let sid = cur.scope_id;
                        if let Some(n) = count {
                            for idx in 0..n {
                                let full = format!("{rname}{idx}");
                                register_scoped_reg(func, cur, sid, &full, ptx_type);
                            }
                        } else {
                            register_scoped_reg(func, cur, sid, &rname, ptx_type);
                        }
                        if !self.eat_kind(&TokKind::Comma) {
                            break;
                        }
                    }
                    self.eat_kind(&TokKind::Semi);
                    return Ok(());
                }
                ".local" => {
                    self.next();
                    let sid = scopes.last().unwrap().scope_id;
                    let prefix = format!("_loc_{sid}_");
                    let v = self.parse_var_decl(StateSpace::Local, false, &prefix, true)?;
                    let orig = v.name.clone();
                    let msl = v.msl_id.clone();
                    scopes.last_mut().unwrap().sym_aliases.insert(orig, msl);
                    func.local_vars.push(v);
                    return Ok(());
                }
                ".shared" => {
                    self.next();
                    let sid = scopes.last().unwrap().scope_id;
                    let prefix = format!("_smem_{sid}_");
                    let v = self.parse_var_decl(StateSpace::Shared, false, &prefix, true)?;
                    let orig = v.name.clone();
                    let msl = v.msl_id.clone();
                    scopes.last_mut().unwrap().sym_aliases.insert(orig, msl);
                    func.shared_vars.push(v);
                    return Ok(());
                }
                ".param" => {
                    self.next();
                    let sid = scopes.last().unwrap().scope_id;
                    let prefix = format!("_cprm_{sid}_");
                    let v = self.parse_var_decl(StateSpace::Param, false, &prefix, true)?;
                    let orig = v.name.clone();
                    let msl = v.msl_id.clone();
                    scopes.last_mut().unwrap().sym_aliases.insert(orig, msl);
                    func.call_params.push(v);
                    return Ok(());
                }
                ".pragma" | ".loc" | ".file" => {
                    self.skip_until_semi();
                    return Ok(());
                }
                _ => {}
            }
        }

        // Check label: Ident followed by Colon
        if let Some(Tok { kind: TokKind::Ident(lbl), .. }) = self.peek().cloned() {
            if self.toks.get(self.pos + 1).map(|t| &t.kind) == Some(&TokKind::Colon) {
                self.next();
                self.next();
                func.stmts.push(Stmt::Label(lbl));
                return Ok(());
            }
        }

        // Parse optional guard `@%p` / `@!%p`
        let line = self.line();
        let guard = if self.eat_kind(&TokKind::At) {
            let negated = self.eat_kind(&TokKind::Bang);
            let pname = self.expect_ident()?;
            let resolved = resolve_reg_name(scopes, &pname);
            Some(Guard { pred_reg: resolved, negated })
        } else {
            None
        };

        let op_full = self.expect_ident()?;
        let mut parts = op_full.split('.');
        let opcode = parts.next().unwrap_or("").to_string();
        let mods: Vec<String> = parts.map(|s| s.to_string()).collect();

        if opcode == "call" {
            let uni = mods.iter().any(|m| m == "uni");
            let mut ret_params = Vec::new();
            if self.peek().map(|t| &t.kind) == Some(&TokKind::LParen) {
                self.next();
                while self.peek().map(|t| &t.kind) != Some(&TokKind::RParen) {
                    let rp = self.expect_ident()?;
                    ret_params.push(resolve_sym_name(scopes, &rp));
                    if !self.eat_kind(&TokKind::Comma) {
                        break;
                    }
                }
                self.expect_kind(TokKind::RParen)?;
                self.eat_kind(&TokKind::Comma);
            }
            let callee = self.expect_ident()?;
            let mut arg_params = Vec::new();
            if self.eat_kind(&TokKind::Comma) && self.peek().map(|t| &t.kind) == Some(&TokKind::LParen) {
                self.next();
                while self.peek().map(|t| &t.kind) != Some(&TokKind::RParen) {
                    let ap = self.expect_ident()?;
                    arg_params.push(resolve_sym_name(scopes, &ap));
                    if !self.eat_kind(&TokKind::Comma) {
                        break;
                    }
                }
                self.expect_kind(TokKind::RParen)?;
            }
            // Optional call prototype list `, proto`
            if self.eat_kind(&TokKind::Comma) {
                let _ = self.expect_ident()?;
            }
            self.expect_kind(TokKind::Semi)?;
            func.stmts.push(Stmt::Call { line, guard, uni, ret_params, callee, arg_params });
            return Ok(());
        }

        // Normal instruction operands up to `;`
        let mut operands = Vec::new();
        while self.peek().map(|t| &t.kind) != Some(&TokKind::Semi) {
            if self.peek().is_none() {
                return Err(format!("line {line}: EOF before ';' in instruction {op_full}"));
            }
            let op = self.parse_operand(scopes)?;
            operands.push(op);
            if !self.eat_kind(&TokKind::Comma) {
                break;
            }
        }
        self.expect_kind(TokKind::Semi)?;
        func.stmts.push(Stmt::Instr { line, guard, opcode, mods, operands });
        Ok(())
    }

    fn parse_operand(&mut self, scopes: &[ScopeMaps]) -> Result<Operand, String> {
        let first = self.parse_atom_operand(scopes)?;
        if self.eat_kind(&TokKind::Pipe) {
            let second = self.parse_atom_operand(scopes)?;
            return Ok(Operand::Pair(Box::new(first), Box::new(second)));
        }
        Ok(first)
    }

    fn parse_atom_operand(&mut self, scopes: &[ScopeMaps]) -> Result<Operand, String> {
        let line = self.line();
        if self.eat_kind(&TokKind::Bang) {
            let inner = self.parse_atom_operand(scopes)?;
            return Ok(Operand::Neg(Box::new(inner)));
        }
        if self.eat_kind(&TokKind::Minus) {
            match self.next() {
                Some(Tok { kind: TokKind::Int(v), .. }) => return Ok(Operand::ImmInt(-v)),
                Some(Tok { kind: TokKind::FloatLit(s), .. }) => {
                    let f: f64 = s.parse().unwrap_or(0.0);
                    return Ok(Operand::ImmF64(-f));
                }
                other => return Err(format!("line {line}: unexpected token after '-': {:?}", other.map(|t| t.kind))),
            }
        }
        if self.eat_kind(&TokKind::LBrace) {
            let mut items = Vec::new();
            while self.peek().map(|t| &t.kind) != Some(&TokKind::RBrace) {
                items.push(self.parse_atom_operand(scopes)?);
                if !self.eat_kind(&TokKind::Comma) {
                    break;
                }
            }
            self.expect_kind(TokKind::RBrace)?;
            return Ok(Operand::Vec(items));
        }
        if self.eat_kind(&TokKind::LBracket) {
            let base = self.parse_atom_operand(scopes)?;
            if self.eat_kind(&TokKind::Comma) {
                let coords = match self.parse_atom_operand(scopes)? {
                    Operand::Vec(v) => v,
                    single => vec![single],
                };
                self.expect_kind(TokKind::RBracket)?;
                return Ok(Operand::TexAddr { obj: Box::new(base), coords });
            }
            let mut offset = 0i64;
            if self.eat_kind(&TokKind::Plus) {
                offset = self.expect_int()? as i64;
            } else if self.eat_kind(&TokKind::Minus) {
                offset = -(self.expect_int()? as i64);
            }
            self.expect_kind(TokKind::RBracket)?;
            return Ok(Operand::Addr { base: Box::new(base), offset });
        }

        match self.next() {
            Some(Tok { kind: TokKind::Int(v), .. }) => Ok(Operand::ImmInt(v)),
            Some(Tok { kind: TokKind::F32Bits(b), .. }) => Ok(Operand::ImmF32Bits(b)),
            Some(Tok { kind: TokKind::F64Bits(b), .. }) => Ok(Operand::ImmF64Bits(b)),
            Some(Tok { kind: TokKind::FloatLit(s), .. }) => Ok(Operand::ImmF64(s.parse().unwrap_or(0.0))),
            Some(Tok { kind: TokKind::Ident(s), .. }) => {
                if s == "_" {
                    return Ok(Operand::Sink);
                }
                if let Some(sr) = parse_special_reg(&s) {
                    return Ok(Operand::Special(sr));
                }
                if is_declared_reg(scopes, &s) {
                    return Ok(Operand::Reg(resolve_reg_name(scopes, &s)));
                }
                let sym = resolve_sym_name(scopes, &s);
                if self.eat_kind(&TokKind::Plus) {
                    let off = self.expect_int()? as i64;
                    return Ok(Operand::Symbol(sym, off));
                }
                // Unresolved `%...` register heuristic if not symbol
                if s.starts_with('%') {
                    return Ok(Operand::Reg(s));
                }
                Ok(Operand::Symbol(sym, 0))
            }
            other => Err(format!("line {line}: unexpected operand token {:?}", other.map(|t| t.kind))),
        }
    }
}

#[derive(Default)]
struct ScopeMaps {
    scope_id: usize,
    reg_aliases: HashMap<String, String>,
    sym_aliases: HashMap<String, String>,
}

fn register_scoped_reg(
    func: &mut FunctionDef,
    scope: &mut ScopeMaps,
    sid: usize,
    name: &str,
    ptx_type: PtxType,
) {
    let unique = if sid == 0 {
        name.to_string()
    } else {
        format!("__sc{sid}_{name}")
    };
    scope.reg_aliases.insert(name.to_string(), unique.clone());
    let msl_name = format!("_r_{}", sanitize_ident(&unique));
    if !func.reg_map.contains_key(&unique) {
        let idx = func.regs.len();
        func.regs.push(RegDecl { name: unique.clone(), ptx_type, msl_name });
        func.reg_map.insert(unique, idx);
    }
}

fn is_declared_reg(scopes: &[ScopeMaps], name: &str) -> bool {
    scopes.iter().rev().any(|s| s.reg_aliases.contains_key(name))
}

fn resolve_reg_name(scopes: &[ScopeMaps], name: &str) -> String {
    for s in scopes.iter().rev() {
        if let Some(r) = s.reg_aliases.get(name) {
            return r.clone();
        }
    }
    name.to_string()
}

fn resolve_sym_name(scopes: &[ScopeMaps], name: &str) -> String {
    for s in scopes.iter().rev() {
        if let Some(r) = s.sym_aliases.get(name) {
            return r.clone();
        }
    }
    name.to_string()
}

pub fn sanitize_ident(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        if ch.is_ascii_alphanumeric() || ch == '_' {
            out.push(ch);
        } else {
            out.push('_');
        }
    }
    if out.is_empty() || out.as_bytes()[0].is_ascii_digit() {
        format!("_{out}")
    } else {
        out
    }
}

fn parse_special_reg(s: &str) -> Option<SpecialReg> {
    match s {
        "%tid.x" => Some(SpecialReg::Tid(0)),
        "%tid.y" => Some(SpecialReg::Tid(1)),
        "%tid.z" => Some(SpecialReg::Tid(2)),
        "%ntid.x" => Some(SpecialReg::Ntid(0)),
        "%ntid.y" => Some(SpecialReg::Ntid(1)),
        "%ntid.z" => Some(SpecialReg::Ntid(2)),
        "%ctaid.x" => Some(SpecialReg::Ctaid(0)),
        "%ctaid.y" => Some(SpecialReg::Ctaid(1)),
        "%ctaid.z" => Some(SpecialReg::Ctaid(2)),
        "%nctaid.x" => Some(SpecialReg::Nctaid(0)),
        "%nctaid.y" => Some(SpecialReg::Nctaid(1)),
        "%nctaid.z" => Some(SpecialReg::Nctaid(2)),
        "%laneid" => Some(SpecialReg::LaneId),
        "%warpid" => Some(SpecialReg::WarpId),
        "%nwarpid" => Some(SpecialReg::WarpSz),
        "%warpsize" | "WARP_SZ" => Some(SpecialReg::WarpSz),
        "%lanemask_eq" => Some(SpecialReg::LaneMaskEq),
        "%lanemask_lt" => Some(SpecialReg::LaneMaskLt),
        "%lanemask_le" => Some(SpecialReg::LaneMaskLe),
        "%lanemask_gt" => Some(SpecialReg::LaneMaskGt),
        "%lanemask_ge" => Some(SpecialReg::LaneMaskGe),
        "%clock" => Some(SpecialReg::Clock),
        "%clock64" => Some(SpecialReg::Clock64),
        "%globaltimer" => Some(SpecialReg::GlobalTimer),
        _ => None,
    }
}

fn push_int_le(val: i128, sz: usize, out: &mut Vec<u8>) {
    let u = val as u64;
    let bytes = u.to_le_bytes();
    out.extend_from_slice(&bytes[..sz.min(8)]);
}

fn push_float_le(val: f64, sz: usize, out: &mut Vec<u8>) {
    if sz == 4 {
        out.extend_from_slice(&(val as f32).to_bits().to_le_bytes());
    } else {
        out.extend_from_slice(&val.to_bits().to_le_bytes());
    }
}

pub fn parse_ptx(src: &str) -> Result<PtxModule, String> {
    let toks = tokenize(src)?;
    let mut p = Parser { toks, pos: 0 };
    let mut module = PtxModule {
        version_major: 8,
        version_minor: 0,
        sm_arch: 75,
        address_size: 64,
        globals: Vec::new(),
        consts: Vec::new(),
        extern_shared: Vec::new(),
        module_shared: Vec::new(),
        functions: Vec::new(),
    };

    while let Some(tok) = p.peek().cloned() {
        let line = tok.line;
        let TokKind::Ident(id) = tok.kind else {
            p.next();
            continue;
        };
        match id.as_str() {
            ".version" => {
                p.next();
                if let Some(Tok { kind: TokKind::FloatLit(v), .. }) = p.next() {
                    let mut parts = v.split('.');
                    module.version_major = parts.next().and_then(|x| x.parse().ok()).unwrap_or(8);
                    module.version_minor = parts.next().and_then(|x| x.parse().ok()).unwrap_or(0);
                }
            }
            ".target" => {
                p.next();
                while let Some(t) = p.peek_ident().map(|s| s.to_string()) {
                    p.next();
                    if let Some(rest) = t.strip_prefix("sm_") {
                        if let Ok(arch) = rest.parse::<u32>() {
                            module.sm_arch = arch;
                        }
                    }
                    if !p.eat_kind(&TokKind::Comma) {
                        break;
                    }
                }
            }
            ".address_size" => {
                p.next();
                module.address_size = p.expect_int()? as u32;
            }
            ".pragma" | ".file" | ".loc" | ".section" | ".dwarf" => {
                p.skip_until_semi();
            }
            ".visible" | ".extern" | ".weak" | ".common" | ".entry" | ".func" | ".global"
            | ".const" | ".shared" | ".texref" | ".surfref" | ".samplerref" => {
                let mut is_visible = false;
                let mut is_extern = false;
                loop {
                    match p.peek_ident() {
                        Some(".visible") => { p.next(); is_visible = true; }
                        Some(".extern") => { p.next(); is_extern = true; }
                        Some(".weak") | Some(".common") => { p.next(); }
                        _ => break,
                    }
                }
                let next_kw = p.expect_ident()?;
                match next_kw.as_str() {
                    ".entry" => {
                        let f = p.parse_function(true, is_visible, is_extern)?;
                        module.functions.push(f);
                    }
                    ".func" => {
                        let f = p.parse_function(false, is_visible, is_extern)?;
                        module.functions.push(f);
                    }
                    ".global" => {
                        let v = p.parse_var_decl(StateSpace::Global, is_extern, "_g_", true)?;
                        module.globals.push(v);
                    }
                    ".const" => {
                        let v = p.parse_var_decl(StateSpace::Const, is_extern, "_c_", true)?;
                        module.consts.push(v);
                    }
                    ".shared" => {
                        let v = p.parse_var_decl(StateSpace::Shared, is_extern, "_ms_", true)?;
                        if is_extern || v.array_len == Some(0) {
                            module.extern_shared.push(v);
                        } else {
                            module.module_shared.push(v);
                        }
                    }
                    ".texref" | ".surfref" | ".samplerref" => {
                        p.skip_until_semi();
                    }
                    other => {
                        return Err(format!("line {line}: unexpected top-level directive {other}"));
                    }
                }
            }
            other => {
                return Err(format!("line {line}: unexpected top-level token {other}"));
            }
        }
    }

    Ok(module)
}
