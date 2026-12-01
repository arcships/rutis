// Public imports and calls made by a v0.25.1 embedding host.
use rutis::host::*;
use rutis::{Ctx, Plugin};
use rutis_host::connect::SpawnPlugin;
use rutis_host::languages::{bun, go, node, python, swift};
use std::path::Path;
use std::time::Duration;

struct Ready;

impl Plugin for Ready {
    type Deps = ();

    async fn apply(&self, _: &Ctx, _: ()) -> rutis::Result {
        Ok(())
    }
}

#[tokio::test]
async fn an_embedding_host_can_build_launchers_and_wait_for_a_plugin() {
    let project = Path::new("example");
    let _launchers = [
        SpawnPlugin::new("node", node::launcher(project), project),
        SpawnPlugin::new("python", python::launcher(project), project),
        SpawnPlugin::new("go", go::launcher(project, project), project),
        SpawnPlugin::new("swift", swift::launcher(project, project), project),
        SpawnPlugin::new("bun", bun::launcher(project, project, project), project),
    ];

    let root = Ctx::root().unwrap();
    let view = root.plugin(Ready);
    view.running(Duration::from_secs(10)).await.unwrap();
    root.shutdown().await.unwrap();
}
