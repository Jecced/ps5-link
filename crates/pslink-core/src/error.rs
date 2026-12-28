use serde::Serialize;
use std::fmt;

pub type Result<T> = std::result::Result<T, Error>;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize)]
#[serde(rename_all = "snake_case")]
#[repr(u8)]
pub enum Kind {
    Input = 2,
    Unreachable = 3,
    Conflict = 4,
    Mismatch = 5,
    Service = 6,
    Unknown = 7,
    Local = 8,
}

#[derive(Debug, Serialize)]
pub struct Error {
    pub kind: Kind,
    pub message: String,
}

impl Error {
    pub fn new(kind: Kind, message: impl Into<String>) -> Self {
        Self {
            kind,
            message: message.into(),
        }
    }

    pub fn input(s: impl Into<String>) -> Self {
        Self::new(Kind::Input, s)
    }
    pub fn conflict(s: impl Into<String>) -> Self {
        Self::new(Kind::Conflict, s)
    }
    pub fn service(s: impl Into<String>) -> Self {
        Self::new(Kind::Service, s)
    }
    pub fn unknown(s: impl Into<String>) -> Self {
        Self::new(Kind::Unknown, s)
    }

    pub fn context(self, context: impl fmt::Display) -> Self {
        Self::new(self.kind, format!("{context}。{}", self.message))
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}
impl std::error::Error for Error {}

impl From<std::io::Error> for Error {
    fn from(e: std::io::Error) -> Self {
        let kind = if e.kind() == std::io::ErrorKind::AlreadyExists {
            Kind::Conflict
        } else {
            Kind::Local
        };
        Self::new(kind, e.to_string())
    }
}
