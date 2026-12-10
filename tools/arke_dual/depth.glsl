float hbDepth(float z, float radius) {

    return min(0.99999994, radius/(radius-1.0)*(1.0-1.0/max(z,1.0)));
}
