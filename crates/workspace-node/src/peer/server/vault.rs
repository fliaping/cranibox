//! Signed owner roster synchronization, restricted to verified owner devices.
use super::{App, Caller, Encrypted, Failure, check_target, failure};
use axum::{
    Extension, Json, Router,
    extract::{Path, Request, State},
    http::StatusCode,
    response::{IntoResponse, Response},
    routing::any,
};
use cranibox_contracts::roster::RosterView;
use serde_json::{Value, json};
use std::{collections::HashMap, sync::Arc};

pub(super) fn routes(_app: App) -> Router<App> {
    Router::new()
        .route("/", any(handle))
        .route("/{*rest}", any(handle))
}

/// Owner identity control-plane authentication, independent of application grants.
pub(super) async fn authorize_owner_channel(
    app: &App,
    caller: &Caller,
    node: &str,
    encrypted: bool,
) -> Result<Arc<crate::models::Models>, Failure> {
    check_target(app, node)?;
    if !encrypted || !caller.grant.peer.as_ref().is_some_and(|p| p.verified) {
        return Err(failure(
            StatusCode::FORBIDDEN,
            "verified end-to-end owner channel required",
        ));
    }
    let roster = agent_workspace_runtime::peers::roster::RosterStore::load(
        app.path.with_file_name("models").join("roster.json"),
    )
    .map_err(|_| failure(StatusCode::FORBIDDEN, "owner roster membership required"))?;
    if !roster.is_owner_node(&app.node) || !roster.is_owner_node(&caller.node) {
        return Err(failure(
            StatusCode::FORBIDDEN,
            "owner roster membership required",
        ));
    }
    let service = app.models().await.map_err(|_| {
        failure(
            StatusCode::SERVICE_UNAVAILABLE,
            "identity service unavailable",
        )
    })?;
    if !service.roster.is_owner_node(&app.node) || !service.roster.is_owner_node(&caller.node) {
        return Err(failure(
            StatusCode::FORBIDDEN,
            "owner roster membership required",
        ));
    }
    Ok(service)
}

async fn handle(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
    Path(params): Path<HashMap<String, String>>,
    request: Request,
) -> Response {
    let path = params.get("rest").map_or("", String::as_str);
    let node = params.get("node").map_or("", String::as_str);
    if path != "roster" {
        return failure(StatusCode::NOT_FOUND, "unknown route").into_response();
    }
    let service = match authorize_owner_channel(&app, &caller, node, encrypted.is_some()).await {
        Ok(s) => s,
        Err(e) => return e.into_response(),
    };
    if request.method() == axum::http::Method::GET {
        return Json(json!(service.roster.current())).into_response();
    }
    if request.method() != axum::http::Method::POST {
        return failure(StatusCode::METHOD_NOT_ALLOWED, "POST required").into_response();
    }
    let bytes = match axum::body::to_bytes(request.into_body(), 1024 * 1024).await {
        Ok(b) => b,
        Err(_) => {
            return failure(StatusCode::PAYLOAD_TOO_LARGE, "roster bundle too large")
                .into_response();
        }
    };
    let value: Value = match serde_json::from_slice(&bytes) {
        Ok(v) => v,
        Err(_) => return bad().into_response(),
    };
    let result: Result<Value, Failure> =
        serde_json::from_value(value)
            .map_err(|_| bad())
            .and_then(|r| {
                service
                    .install_roster(r)
                    .map(|_| json!({}))
                    .map_err(|_| bad())
            });
    match result {
        Ok(v) => Json(v).into_response(),
        Err(e) => e.into_response(),
    }
}

fn bad() -> Failure {
    failure(StatusCode::BAD_REQUEST, "invalid signed roster")
}
