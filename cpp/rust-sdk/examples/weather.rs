//! A prebuilt provider for the service replacement matrix.
use rutis_plugin::{json, serve, Argument, Context, Definition, Plugin, Result, Value};

struct Weather;

impl Plugin for Weather {
    fn define() -> Definition {
        Definition::new("weather").provide("weather", &["today"])
    }

    fn load(_: &Context<'_>, _: Value) -> Result<Self> {
        Ok(Self)
    }

    fn call_arguments(
        &self,
        _: &Context<'_>,
        _: &str,
        method: &str,
        _: &[Argument],
    ) -> Result<Argument> {
        match method {
            "today" => Ok(json!("rust").into()),
            _ => Err("unknown method".into()),
        }
    }
}

fn main() -> Result<()> {
    serve::<Weather>()
}
