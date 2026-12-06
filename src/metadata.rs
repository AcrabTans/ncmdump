use std::collections::BTreeMap;

#[derive(Default)]
pub struct Tags {
    pub title: String,
    pub artist: String,
    pub album: String,
    pub duration: Option<f64>,
    pub bitrate: Option<u32>,
}

#[derive(Default)]
enum Value {
    #[default]
    Other,
    String(String),
    Number(u32),
    Array(Vec<Value>),
    Object(BTreeMap<String, Value>),
}

impl Value {
    fn string(&self) -> Option<&str> {
        if let Self::String(value) = self {
            Some(value)
        } else {
            None
        }
    }

    fn number(&self) -> Option<u32> {
        match self {
            Self::Number(value) => Some(*value),
            Self::String(value) => value.parse().ok(),
            _ => None,
        }
    }
}

struct Parser<'a>(&'a str);

impl Parser<'_> {
    fn take(&mut self, prefix: &str) -> bool {
        if let Some(rest) = self.0.strip_prefix(prefix) {
            self.0 = rest;
            true
        } else {
            false
        }
    }

    fn word(&mut self) -> Option<String> {
        if !self.take("\"") {
            return None;
        }
        let mut result = String::new();
        let mut chars = self.0.chars();
        while let Some(ch) = chars.next() {
            match ch {
                '"' => {
                    self.0 = chars.as_str();
                    return Some(result);
                }
                '\\' => match chars.next()? {
                    escaped @ ('"' | '\\' | '/') => result.push(escaped),
                    'n' => result.push('\n'),
                    'r' => result.push('\r'),
                    't' => result.push('\t'),
                    'b' => result.push('\x08'),
                    'f' => result.push('\x0c'),
                    'u' => {
                        fn unicode(chars: &mut std::str::Chars<'_>) -> Option<u16> {
                            let mut value = 0;
                            for _ in 0..4 {
                                value = value * 16 + chars.next()?.to_digit(16)? as u16;
                            }
                            Some(value)
                        }
                        let first = unicode(&mut chars)?;
                        if (0xd800..=0xdbff).contains(&first) {
                            if chars.next()? != '\\' || chars.next()? != 'u' {
                                return None;
                            }
                            let second = unicode(&mut chars)?;
                            result.push(char::decode_utf16([first, second]).next()?.ok()?);
                            if !(0xdc00..=0xdfff).contains(&second) {
                                return None;
                            }
                        } else {
                            result.push(char::from_u32(u32::from(first))?);
                        }
                    }
                    _ => return None,
                },
                ch if !ch.is_control() => result.push(ch),
                _ => return None,
            }
        }
        None
    }

    fn value(&mut self, depth: usize) -> Option<Value> {
        if depth > 32 {
            return None;
        }
        self.0 = self.0.trim_start();
        if self.take("{") {
            let mut fields = BTreeMap::new();
            self.0 = self.0.trim_start();
            if self.take("}") {
                return Some(Value::Object(fields));
            }
            loop {
                self.0 = self.0.trim_start();
                let key = self.word()?;
                self.0 = self.0.trim_start();
                if !self.take(":") {
                    return None;
                }
                fields.insert(key, self.value(depth + 1)?);
                self.0 = self.0.trim_start();
                if self.take("}") {
                    return Some(Value::Object(fields));
                }
                if !self.take(",") {
                    return None;
                }
            }
        }
        if self.take("[") {
            let mut list = Vec::new();
            self.0 = self.0.trim_start();
            if self.take("]") {
                return Some(Value::Array(list));
            }
            loop {
                list.push(self.value(depth + 1)?);
                self.0 = self.0.trim_start();
                if self.take("]") {
                    return Some(Value::Array(list));
                }
                if !self.take(",") {
                    return None;
                }
            }
        }
        if self.0.starts_with('"') {
            return self.word().map(Value::String);
        }
        let end = self
            .0
            .find(|ch: char| ch.is_whitespace() || matches!(ch, ',' | ']' | '}'))
            .unwrap_or(self.0.len());
        if end == 0 {
            return None;
        }
        let (literal, rest) = self.0.split_at(end);
        self.0 = rest;
        Some(literal.parse().map(Value::Number).unwrap_or(Value::Other))
    }
}

pub fn parse(bytes: &[u8]) -> Tags {
    let Ok(text) = std::str::from_utf8(bytes) else {
        return Tags::default();
    };
    let content = text.find('{').map_or(text, |start| &text[start..]);
    let Some(Value::Object(fields)) = Parser(content).value(0) else {
        return Tags::default();
    };
    let fields = match fields.get("mainMusic") {
        Some(Value::Object(inner)) => inner,
        _ => &fields,
    };
    let get = |key| fields.get(key).unwrap_or(&Value::Other);
    let artist = match get("artist") {
        Value::Array(artists) => artists
            .iter()
            .filter_map(|value| match value {
                Value::Array(parts) => parts.first()?.string(),
                Value::Object(entry) => entry.get("name")?.string(),
                value => value.string(),
            })
            .collect::<Vec<_>>()
            .join(" / "),
        value => value.string().unwrap_or_default().to_owned(),
    };
    Tags {
        title: get("musicName").string().unwrap_or_default().to_owned(),
        artist,
        album: get("album").string().unwrap_or_default().to_owned(),
        duration: get("duration")
            .number()
            .filter(|ms| *ms > 0)
            .map(|ms| f64::from(ms) / 1000.0),
        bitrate: get("bitrate")
            .number()
            .filter(|bps| *bps >= 8000)
            .map(|bps| bps / 1000),
    }
}
