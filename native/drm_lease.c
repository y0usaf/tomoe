#include "internal.h"
#include <unistd.h>
#include "drm-lease-v1-protocol.h"

struct lease_device {
    struct wl_resource *resource;
    struct tomoe *server;
    struct wl_list link;
    struct wl_listener client_destroy;
    bool ready, dirty;
};

struct lease_offer {
    struct wl_resource *resource;
    struct lease_device *device;
    uint32_t connector_id;
    struct wl_list link;
};

struct lease_request {
    struct wl_resource *resource;
    struct tomoe *server;
    uint32_t connectors[KMS_LEASE_CONNECTORS];
    size_t count, requested;
    bool refused;
};

struct lease {
    struct wl_resource *resource;
    struct tomoe *server;
    uint32_t lessee_id;
    uint32_t connectors[KMS_LEASE_CONNECTORS];
    size_t count;
    struct wl_list link;
};

static const struct wp_drm_lease_connector_v1_interface connector_impl;

static void devices_done(struct tomoe *s) {
    struct lease_device *device;
    wl_list_for_each(device, &s->drm_lease_devices, link) {
        bool dirty = device->dirty;
        device->dirty = false;
        if (dirty && device->ready) wp_drm_lease_device_v1_send_done(device->resource);
    }
}

static void offer_detach(struct lease_offer *offer) {
    if (!offer) return;
    wl_resource_set_user_data(offer->resource, NULL);
    wl_list_remove(&offer->link);
    free(offer);
}

static void offer_resource_destroy(struct wl_resource *resource) {
    offer_detach(wl_resource_get_user_data(resource));
}

static void offer_send(struct lease_device *device, const struct lease_connector *connector) {
    struct tomoe *s = device->server;
    struct lease_offer *offer;
    wl_list_for_each(offer, &s->drm_lease_offers, link)
        if (offer->device == device && offer->connector_id == connector->id) return;
    struct wl_client *client = wl_resource_get_client(device->resource);
    struct wl_resource *resource = wl_resource_create(client, &wp_drm_lease_connector_v1_interface,
        wl_resource_get_version(device->resource), 0);
    offer = resource ? calloc(1, sizeof(*offer)) : NULL;
    if (!offer) {
        if (resource) wl_resource_destroy(resource);
        wl_client_post_no_memory(client);
        return;
    }
    offer->resource = resource;
    offer->device = device;
    offer->connector_id = connector->id;
    wl_resource_set_implementation(resource, &connector_impl, offer, offer_resource_destroy);
    wl_list_insert(&s->drm_lease_offers, &offer->link);
    wp_drm_lease_device_v1_send_connector(device->resource, resource);
    wp_drm_lease_connector_v1_send_name(resource, connector->name);
    wp_drm_lease_connector_v1_send_description(resource,
        connector->description ? connector->description : connector->name);
    wp_drm_lease_connector_v1_send_connector_id(resource, connector->id);
    wp_drm_lease_connector_v1_send_done(resource);
    device->dirty = true;
}

static bool offerable(struct tomoe *s, const struct lease_connector *connector) {
    return !s->stopping && session_active(s) && connector->connected && !connector->leased;
}

static void offers_withdraw(struct tomoe *s, uint32_t connector_id) {
    struct lease_offer *offer, *next;
    wl_list_for_each_safe(offer, next, &s->drm_lease_offers, link) {
        if (offer->connector_id != connector_id) continue;
        wp_drm_lease_connector_v1_send_withdrawn(offer->resource);
        if (offer->device) offer->device->dirty = true;
        offer_detach(offer);
    }
}

static void offers_announce(struct tomoe *s, uint32_t connector_id) {
    if (!s->kms) return;
    struct lease_connector *connector;
    wl_list_for_each(connector, kms_lease_connectors(s->kms), link) {
        if (connector->id != connector_id || !offerable(s, connector)) continue;
        struct lease_device *device;
        wl_list_for_each(device, &s->drm_lease_devices, link)
            if (device->ready) offer_send(device, connector);
    }
}

static void lease_end(struct lease *lease) {
    if (!lease->lessee_id) return;
    struct tomoe *s = lease->server;
    uint32_t lessee = lease->lessee_id;
    lease->lessee_id = 0;
    if (s->kms) kms_lease_revoke(s->kms, lessee);
    for (size_t i = 0; i < lease->count; i++) offers_announce(s, lease->connectors[i]);
    devices_done(s);
}

static void lease_resource_destroy(struct wl_resource *resource) {
    struct lease *lease = wl_resource_get_user_data(resource);
    lease_end(lease);
    wl_list_remove(&lease->link);
    free(lease);
}

static void destroy(struct wl_client *client, struct wl_resource *resource) {
    wl_resource_destroy(resource);
}

static const struct wp_drm_lease_v1_interface lease_impl = {
    .destroy = destroy,
};

static const struct wp_drm_lease_connector_v1_interface connector_impl = {
    .destroy = destroy,
};

static void request_connector(struct wl_client *client, struct wl_resource *resource,
        struct wl_resource *connector_resource) {
    struct lease_request *request = wl_resource_get_user_data(resource);
    struct lease_offer *offer = wl_resource_get_user_data(connector_resource);
    request->requested++;
    if (!offer) {
        request->refused = true;
        return;
    }
    for (size_t i = 0; i < request->count; i++) {
        if (request->connectors[i] != offer->connector_id) continue;
        wl_resource_post_error(resource, WP_DRM_LEASE_REQUEST_V1_ERROR_DUPLICATE_CONNECTOR,
            "connector %u was requested twice", offer->connector_id);
        return;
    }
    if (request->count == KMS_LEASE_CONNECTORS) {
        request->refused = true;
        return;
    }
    request->connectors[request->count++] = offer->connector_id;
}

static void submit(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    struct lease_request *request = wl_resource_get_user_data(resource);
    struct tomoe *s = request->server;
    if (!request->requested) {
        wl_resource_post_error(resource, WP_DRM_LEASE_REQUEST_V1_ERROR_EMPTY_LEASE,
            "the lease request has no connectors");
        return;
    }
    struct wl_resource *lease_resource = wl_resource_create(client, &wp_drm_lease_v1_interface,
        wl_resource_get_version(resource), id);
    struct lease *lease = lease_resource ? calloc(1, sizeof(*lease)) : NULL;
    if (!lease) {
        if (lease_resource) wl_resource_destroy(lease_resource);
        wl_client_post_no_memory(client);
        wl_resource_destroy(resource);
        return;
    }
    lease->resource = lease_resource;
    lease->server = s;
    wl_resource_set_implementation(lease_resource, &lease_impl, lease, lease_resource_destroy);
    wl_list_insert(&s->drm_leases, &lease->link);
    uint32_t crtcs[KMS_LEASE_CONNECTORS];
    size_t crtc_count = 0;
    int fd = -1;
    if (request->refused || !s->kms || !kms_lease_create(s->kms, request->connectors,
            request->count, &fd, &lease->lessee_id, crtcs, &crtc_count)) {
        wp_drm_lease_v1_send_finished(lease_resource);
        wl_resource_destroy(resource);
        return;
    }
    memcpy(lease->connectors, request->connectors, request->count * sizeof(*lease->connectors));
    lease->count = request->count;
    wp_drm_lease_v1_send_lease_fd(lease_resource, fd);
    close(fd);
    for (size_t i = 0; i < lease->count; i++) offers_withdraw(s, lease->connectors[i]);
    devices_done(s);
    pid_t pid = 0;
    wl_client_get_credentials(client, &pid, NULL, NULL);
    tomoe_log(LOG_WARNING, "tomoe: DRM lease %u granted to pid %d with %zu CRTCs",
        lease->lessee_id, (int)pid, crtc_count);
    wl_resource_destroy(resource);
}

static const struct wp_drm_lease_request_v1_interface request_impl = {
    .request_connector = request_connector,
    .submit = submit,
};

static void request_resource_destroy(struct wl_resource *resource) {
    free(wl_resource_get_user_data(resource));
}

static void create_lease_request(struct wl_client *client, struct wl_resource *device_resource,
        uint32_t id) {
    struct lease_device *device = wl_resource_get_user_data(device_resource);
    struct wl_resource *resource = wl_resource_create(client, &wp_drm_lease_request_v1_interface,
        wl_resource_get_version(device_resource), id);
    struct lease_request *request = resource ? calloc(1, sizeof(*request)) : NULL;
    if (!request) {
        if (resource) wl_resource_destroy(resource);
        wl_client_post_no_memory(client);
        return;
    }
    request->resource = resource;
    request->server = device->server;
    wl_resource_set_implementation(resource, &request_impl, request, request_resource_destroy);
}

static void release(struct wl_client *client, struct wl_resource *resource) {
    wp_drm_lease_device_v1_send_released(resource);
    wl_resource_destroy(resource);
}

static const struct wp_drm_lease_device_v1_interface device_impl = {
    .create_lease_request = create_lease_request,
    .release = release,
};

static void client_destroyed(struct wl_listener *listener, void *data) {
    struct lease_device *device = wl_container_of(listener, device, client_destroy);
    device->ready = false;
}

static void device_resource_destroy(struct wl_resource *resource) {
    struct lease_device *device = wl_resource_get_user_data(resource);
    detach(&device->client_destroy);
    struct lease_offer *offer;
    wl_list_for_each(offer, &device->server->drm_lease_offers, link)
        if (offer->device == device) offer->device = NULL;
    wl_list_remove(&device->link);
    free(device);
}

static void bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct tomoe *s = data;
    struct wl_resource *resource = wl_resource_create(client, &wp_drm_lease_device_v1_interface,
        version, id);
    struct lease_device *device = resource ? calloc(1, sizeof(*device)) : NULL;
    if (!device) {
        if (resource) wl_resource_destroy(resource);
        wl_client_post_no_memory(client);
        return;
    }
    device->resource = resource;
    device->server = s;
    wl_resource_set_implementation(resource, &device_impl, device, device_resource_destroy);
    wl_list_insert(&s->drm_lease_devices, &device->link);
    device->client_destroy.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &device->client_destroy);
    int fd = s->kms ? kms_lease_drm_fd(s->kms) : -1;
    if (fd < 0) {
        tomoe_log(LOG_ERROR, "tomoe: no unprivileged DRM descriptor for a lease client: %s",
            strerror(errno));
        wp_drm_lease_device_v1_send_done(resource);
        return;
    }
    wp_drm_lease_device_v1_send_drm_fd(resource, fd);
    close(fd);
    device->ready = true;
    struct lease_connector *connector;
    wl_list_for_each(connector, kms_lease_connectors(s->kms), link)
        if (offerable(s, connector)) offer_send(device, connector);
    device->dirty = false;
    wp_drm_lease_device_v1_send_done(resource);
}

bool drm_lease_listen(struct tomoe *s) {
    return !s->kms || wl_global_create(s->display, &wp_drm_lease_device_v1_interface, 1, s, bind);
}

void drm_lease_on_connector_add(struct tomoe *s, const struct lease_connector *connector) {
    if (!offerable(s, connector)) return;
    struct lease_device *device;
    wl_list_for_each(device, &s->drm_lease_devices, link)
        if (device->ready) offer_send(device, connector);
    devices_done(s);
}

void drm_lease_on_connector_remove(struct tomoe *s, const struct lease_connector *connector) {
    offers_withdraw(s, connector->id);
    struct lease *lease;
    wl_list_for_each(lease, &s->drm_leases, link) {
        bool holds = false;
        for (size_t i = 0; lease->lessee_id && i < lease->count; i++)
            holds |= lease->connectors[i] == connector->id;
        if (!holds) continue;
        wp_drm_lease_v1_send_finished(lease->resource);
        lease_end(lease);
    }
    devices_done(s);
}
