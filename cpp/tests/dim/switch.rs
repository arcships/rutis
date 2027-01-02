#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
#[ignore = "run via the Rutis distribution drill"]
async fn rutis_distribution_switch() {
    let trial = PathBuf::from(std::env::var_os("DIM_SWITCH_DIR").unwrap());
    let mut parts = fixture();
    parts.python = Some(PythonConfig {
        interpreter: std::env::var_os("DIM_TEST_PYTHON").unwrap().into(),
        project: trial.clone(),
        packages: None,
    });
    parts.rows = vec![json!({
        "id":"upgrade", "name":"py:session_plugin", "provides":{}, "config":{}
    })];
    let (server, agent) = launch_stored(ServerConfig {
        unix_path: Some(trial.join("server.sock")),
        database_path: Some(trial.join("sessions.sqlite")),
        session_typescript: Some(parts),
        ..Default::default()
    })
    .await;
    let mut client = Client::new_version(&server, false, 3).await;
    let mut params = create(json!(["py_echo"]));
    params["permissionPolicy"]["allowedTools"] = json!(["py_echo"]);
    let created = client.rpc("session.create", params).await;
    assert_ok(&created);
    let session = created["result"]["sessionId"].as_str().unwrap();
    active(&server, "PythonSessionPart", 1).await;
    for (index, phase) in ["legacy", "candidate", "rollback", "cold"]
        .iter()
        .enumerate()
    {
        let trigger = trial.join(format!("start-{phase}"));
        tokio::time::timeout(Duration::from_secs(100), async {
            while !trigger.exists() {
                tokio::time::sleep(Duration::from_millis(50)).await;
            }
        })
        .await
        .unwrap();
        let command = format!("tool:py_echo {}", json!({"text":phase}));
        submit(&mut client, session, &command).await;
        let history = chain_events(&agent.get_session(session).unwrap(), "main", ..)
            .await
            .unwrap();
        let responses: Vec<_> = history
            .iter()
            .filter_map(|event| match &event.kind {
                EventKind::ToolResult(batch) => batch
                    .results
                    .first()
                    .map(|result| serde_json::to_value(&result.result.content).unwrap()),
                _ => None,
            })
            .collect();
        assert_eq!(responses.len(), index + 1, "{responses:?}");
        let value: Value =
            serde_json::from_str(responses.last().unwrap().as_str().unwrap()).unwrap();
        assert_eq!(
            value,
            json!({"session":session,"branch":"main","phase":phase,
            "target":{"providerId":"local","modelId":"pp-ocr"},"contract":1,"drained":true})
        );
        let pending = trial.join("pending");
        std::fs::write(&pending, value.to_string()).unwrap();
        std::fs::rename(pending, trial.join(format!("done-{phase}"))).unwrap();
    }
    server.shutdown();
    server.join().await.unwrap();
}
