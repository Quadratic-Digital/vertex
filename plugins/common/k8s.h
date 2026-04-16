#pragma once

/*
 * Shared Kubernetes API ops used by AKS and GKE adapters.
 *
 * k8s_init()          — set API server URL, bearer token, optional CA cert path
 * k8s_get_replicas()  — GET deployment → spec.replicas
 * k8s_set_replicas()  — PATCH /scale with merge-patch+json
 * k8s_delete_pod()    — DELETE with gracePeriodSeconds:30
 */

int k8s_init(const char *api_server, const char *bearer_token,
             const char *ca_cert_path);

int k8s_get_replicas(const char *namespace, const char *deployment);
int k8s_set_replicas(const char *namespace, const char *deployment, int n);
int k8s_delete_pod(const char *namespace, const char *pod_name);
