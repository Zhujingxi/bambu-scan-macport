use std::collections::HashMap;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PtxType {
    Pred,
    B8,
    B16,
    B32,
    B64,
    U8,
    U16,
    U32,
    U64,
    S8,
    S16,
    S32,
    S64,
    F16,
    F16x2,
    F32,
    F64,
    TexRef,
    SurfRef,
    SamplerRef,
}

impl PtxType {
    pub fn from_str(s: &str) -> Option<Self> {
        match s {
            ".pred" | "pred" => Some(Self::Pred),
            ".b8" | "b8" => Some(Self::B8),
            ".b16" | "b16" => Some(Self::B16),
            ".b32" | "b32" => Some(Self::B32),
            ".b64" | "b64" => Some(Self::B64),
            ".u8" | "u8" => Some(Self::U8),
            ".u16" | "u16" => Some(Self::U16),
            ".u32" | "u32" => Some(Self::U32),
            ".u64" | "u64" => Some(Self::U64),
            ".s8" | "s8" => Some(Self::S8),
            ".s16" | "s16" => Some(Self::S16),
            ".s32" | "s32" => Some(Self::S32),
            ".s64" | "s64" => Some(Self::S64),
            ".f16" | "f16" => Some(Self::F16),
            ".f16x2" | "f16x2" => Some(Self::F16x2),
            ".f32" | "f32" => Some(Self::F32),
            ".f64" | "f64" => Some(Self::F64),
            ".texref" | "texref" => Some(Self::TexRef),
            ".surfref" | "surfref" => Some(Self::SurfRef),
            ".samplerref" | "samplerref" => Some(Self::SamplerRef),
            _ => None,
        }
    }

    pub fn size_bytes(self) -> u32 {
        match self {
            Self::Pred | Self::B8 | Self::U8 | Self::S8 => 1,
            Self::B16 | Self::U16 | Self::S16 | Self::F16 => 2,
            Self::B32 | Self::U32 | Self::S32 | Self::F32 | Self::F16x2 => 4,
            Self::B64
            | Self::U64
            | Self::S64
            | Self::F64
            | Self::TexRef
            | Self::SurfRef
            | Self::SamplerRef => 8,
        }
    }

    pub fn is_signed(self) -> bool {
        matches!(self, Self::S8 | Self::S16 | Self::S32 | Self::S64)
    }

    pub fn is_float(self) -> bool {
        matches!(self, Self::F16 | Self::F16x2 | Self::F32 | Self::F64)
    }

    pub fn canonical_reg_bits(self) -> u32 {
        match self {
            Self::Pred => 1,
            Self::B8 | Self::U8 | Self::S8 => 8,
            Self::B16 | Self::U16 | Self::S16 | Self::F16 => 16,
            Self::B32 | Self::U32 | Self::S32 | Self::F32 | Self::F16x2 => 32,
            Self::B64
            | Self::U64
            | Self::S64
            | Self::F64
            | Self::TexRef
            | Self::SurfRef
            | Self::SamplerRef => 64,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StateSpace {
    Generic,
    Reg,
    Param,
    Const,
    Global,
    Shared,
    Local,
}

#[derive(Debug, Clone)]
pub struct VarDecl {
    pub name: String,
    pub msl_id: String,
    pub space: StateSpace,
    pub ptx_type: PtxType,
    pub align: u32,
    pub array_len: Option<u32>, // None = scalar, Some(0) = unsized extern [], Some(n) = [n]
    pub is_extern: bool,
    pub init_bytes: Vec<u8>,
}

impl VarDecl {
    pub fn total_bytes(&self) -> u32 {
        let elem = self.ptx_type.size_bytes();
        match self.array_len {
            None => elem,
            Some(n) => elem.saturating_mul(n),
        }
    }

    pub fn effective_align(&self) -> u32 {
        self.align.max(self.ptx_type.size_bytes()).max(1)
    }
}

#[derive(Debug, Clone)]
pub struct RegDecl {
    pub name: String,
    pub ptx_type: PtxType,
    pub msl_name: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SpecialReg {
    Tid(u8),
    Ntid(u8),
    Ctaid(u8),
    Nctaid(u8),
    LaneId,
    WarpId,
    WarpSz,
    LaneMaskEq,
    LaneMaskLt,
    LaneMaskLe,
    LaneMaskGt,
    LaneMaskGe,
    Clock,
    Clock64,
    GlobalTimer,
}

#[derive(Debug, Clone)]
pub enum Operand {
    Reg(String),
    Special(SpecialReg),
    Sink, // `_`
    ImmInt(i128),
    ImmF32Bits(u32),
    ImmF64Bits(u64),
    ImmF64(f64),
    Symbol(String, i64),
    Pair(Box<Operand>, Box<Operand>), // `r|p`
    Vec(Vec<Operand>),                // `{r0, r1, ...}`
    Addr {
        base: Box<Operand>, // Reg or Symbol
        offset: i64,
    },
    TexAddr {
        obj: Box<Operand>,
        coords: Vec<Operand>,
    },
    Neg(Box<Operand>), // `!%p` or `-imm`
}

#[derive(Debug, Clone)]
pub struct Guard {
    pub pred_reg: String,
    pub negated: bool,
}

#[derive(Debug, Clone)]
pub enum Stmt {
    Label(String),
    Instr {
        line: usize,
        guard: Option<Guard>,
        opcode: String,
        mods: Vec<String>,
        operands: Vec<Operand>,
    },
    Call {
        line: usize,
        guard: Option<Guard>,
        uni: bool,
        ret_params: Vec<String>,
        callee: String,
        arg_params: Vec<String>,
    },
}

#[derive(Debug, Clone)]
pub struct FunctionDef {
    pub is_entry: bool,
    pub is_visible: bool,
    pub is_extern: bool,
    pub has_body: bool,
    pub name: String,
    pub ret_params: Vec<VarDecl>,
    pub params: Vec<VarDecl>,
    pub maxntid: Option<[u32; 3]>,
    pub regs: Vec<RegDecl>,
    pub reg_map: HashMap<String, usize>,
    pub local_vars: Vec<VarDecl>,
    pub shared_vars: Vec<VarDecl>,
    pub call_params: Vec<VarDecl>,
    pub stmts: Vec<Stmt>,
}

#[derive(Debug, Clone)]
pub struct PtxModule {
    pub version_major: u32,
    pub version_minor: u32,
    pub sm_arch: u32,
    pub address_size: u32,
    pub globals: Vec<VarDecl>,
    pub consts: Vec<VarDecl>,
    pub extern_shared: Vec<VarDecl>,
    pub module_shared: Vec<VarDecl>,
    pub functions: Vec<FunctionDef>,
}
